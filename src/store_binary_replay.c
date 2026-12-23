/* SPDX-License-Identifier: GPL-2.0-only */
#include "store_binary_replay.h"
#include "fs.h"
#include "store_binary_legacy.h"
#include "store_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Queue creation determines order and content. Edits replace text without
 * changing that creation sequence or content. Keep original field provenance
 * alongside the provisional reducer state, never inferred from equal bytes. */
struct replay_context {
    int fd;
    snag_session_event_fn fn;
    void *opaque;
    bool (*cancelled)(void *opaque);
    void *cancel_opaque;
    uint64_t sequence;
    uint64_t response_sequence;
    bool source_projection; /* Pinned source hydration, without semantic reduction. */
    bool cache_host;
    struct snag_binary_host_source *host;
    struct snag_binary_anchor through;
    const struct snag_binary_checkpoint_index *access;
    struct snag_binary_checkpoint_sources sources;
};

bool
snag_store_binary_prefix_stable(const struct snag_session *source,
    const snag_file_info *before, const snag_file_info *after)
{
    if (snag_file_unchanged(before, after)) return true;
    return source->snapshot_read_only && source->lock_fd < 0 &&
        before->st_dev == after->st_dev && before->st_ino == after->st_ino &&
        before->st_mode == after->st_mode && after->st_size > before->st_size;
}

static void
bytes_hex(char *out, const unsigned char *bytes, size_t size)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < size; ++i) {
        out[i * 2u] = hex[bytes[i] >> 4u];
        out[i * 2u + 1u] = hex[bytes[i] & 15u];
    }
    out[size * 2u] = '\0';
}

static int
read_identity(int fd, uint64_t boundary, struct snag_binary_identity *identity,
    struct snag_binary_anchor *anchor)
{
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    if (boundary < sizeof(header)) return snag_errno(EINVAL);
    size_t position = 0u;
    while (position < sizeof(header)) {
        ssize_t got = snag_pread(fd, header + position, sizeof(header) - position,
            (int64_t)position);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return -1;
        if (!got) return snag_errno(EIO);
        position += (size_t)got;
    }
    return snag_binary_header_decode(header, sizeof(header), identity, anchor);
}

/* The same three field shapes occur in distinct receipt/turn payloads. Keep
 * their typed views and declarations together while hydrating temporary values. */
struct input_fields {
    struct snag_binary_text *text;
    struct snag_binary_content *content;
    struct snag_binary_instructions *instructions;
    struct snag_binary_input_reference *text_ref, *content_ref, *instructions_ref;
};

static struct input_fields
input_fields(struct snag_binary_event *event)
{
    switch (event->kind) {
    case SNAG_BINARY_INPUT_TIMER_RECEIVED:
    case SNAG_BINARY_INPUT_RECEIVED:
        return (struct input_fields){
            &event->data.input.text, &event->data.input.content, &event->data.input.instructions,
            &event->data.input.text_ref, &event->data.input.content_ref,
            &event->data.input.instructions_ref};
    case SNAG_BINARY_FUTURE_TURN_QUEUED:
    case SNAG_BINARY_FUTURE_TURN_EDITED:
        return (struct input_fields){
            &event->data.queued.text, &event->data.queued.content, NULL,
            &event->data.queued.text_ref, &event->data.queued.content_ref, NULL};
    case SNAG_BINARY_STEERING_ADDED:
    case SNAG_BINARY_IRC_REPLY_REMINDER:
        return (struct input_fields){
            &event->data.steering_input.text, &event->data.steering_input.content, NULL,
            &event->data.steering_input.text_ref, &event->data.steering_input.content_ref, NULL};
    case SNAG_BINARY_TURN_STARTED:
        return (struct input_fields){
            &event->data.started.text, &event->data.started.content,
            &event->data.started.instructions, &event->data.started.text_ref,
            &event->data.started.content_ref, &event->data.started.instructions_ref};
    default:
        return (struct input_fields){0};
    }
}

static int
turn_field_matches(const struct replay_context *context,
    const struct snag_binary_turn_start *turn, const struct snag_binary_input_reference *reference,
    enum snag_binary_input_leaf field)
{
    bool queued = turn->origin == SNAG_BINARY_TURN_QUEUED;
    uint64_t wanted = context->sources.input;
    if (queued) {
        const struct snag_binary_checkpoint_queue_source *origin = &context->sources.queue[0];
        wanted = field == SNAG_BINARY_INPUT_TEXT ? origin->text : origin->creation;
        if (wanted < origin->creation) return snag_errno(EINVAL);
    }
    if (!wanted || wanted >= context->sequence) return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    int rc = -1;
    if (snag_binary_checkpoint_batch_find(context->fd, &context->through, context->access, wanted,
            &scratch, &batch, &before) < 0) goto done;
    size_t cursor = SNAG_BINARY_BATCH_HEADER_SIZE;
    struct snag_binary_record record;
    uint64_t sequence;
    while ((rc = snag_binary_record_next(&batch, &cursor, &record, &sequence)) == 0) {
        if (sequence != wanted) continue;
        struct snag_binary_event source;
        rc = snag_errno(EINVAL);
        if (record.flags || snag_binary_event_decode(&record, &source) < 0) goto done;
        if (queued) {
            enum snag_binary_kind kind = wanted == context->sources.queue[0].creation ?
                SNAG_BINARY_FUTURE_TURN_QUEUED : SNAG_BINARY_FUTURE_TURN_EDITED;
            if (record.kind != kind ||
                memcmp(source.data.queued.id, turn->queue_id, sizeof(turn->queue_id))) goto done;
        } else if (record.kind == SNAG_BINARY_IRC_ADMITTED) {
            struct snag_binary_record input = source.data.irc_admitted.input;
            if (input.kind != SNAG_BINARY_INPUT_RECEIVED ||
                snag_binary_event_decode(&input, &source) < 0) goto done;
        } else if (record.kind != SNAG_BINARY_INPUT_RECEIVED &&
            record.kind != SNAG_BINARY_INPUT_TIMER_RECEIVED) {
            goto done;
        }
        struct input_fields fields = input_fields(&source);
        const struct snag_binary_input_reference *declared = field == SNAG_BINARY_INPUT_TEXT ?
            fields.text_ref : field == SNAG_BINARY_INPUT_CONTENT ?
            fields.content_ref : fields.instructions_ref;
        if (!declared) goto done;
        struct snag_binary_input_reference canonical = *declared;
        if (declared->field) {
            /* The current receipt may declare an older original, but cannot
             * introduce a chain or acquire its identity from equal bytes. */
            if (!canonical.target.sequence || canonical.target.sequence >= wanted) goto done;
        } else {
            canonical.field = field;
            /* Embedded literal offsets remain relative to the outer record. */
            if (snag_binary_input_ref_create(&batch, wanted, field, &canonical.target) < 0)
                goto done;
        }
        rc = reference->field == canonical.field &&
            reference->target.sequence == canonical.target.sequence &&
            reference->target.offset == canonical.target.offset &&
            reference->target.size == canonical.target.size ? 0 : snag_errno(EINVAL);
        goto done;
    }
    if (rc == 1) rc = snag_errno(EINVAL);
 done:
    snag_buf_free(&scratch);
    return rc;
}

static int
read_input_field(const struct replay_context *context,
    const struct snag_binary_turn_start *turn, const struct snag_binary_input_reference *reference,
    enum snag_binary_input_leaf field, struct snag_buf *scratch, const unsigned char **view)
{
    if (!reference->target.sequence || reference->target.sequence >= context->sequence)
        return snag_errno(EINVAL);
    /* Queued receipts carry no instruction list; that declaration belongs to
     * the current turn, while its text/content still bind to queue receipts. */
    bool declared_by_turn = turn && (turn->origin == SNAG_BINARY_TURN_GOAL ||
        (turn->origin == SNAG_BINARY_TURN_QUEUED && field == SNAG_BINARY_INPUT_INSTRUCTIONS));
    if (turn && !declared_by_turn &&
        turn_field_matches(context, turn, reference, field) < 0) {
        return -1;
    }
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    if (snag_binary_checkpoint_batch_find(context->fd, &context->through, context->access,
            reference->target.sequence, scratch, &batch, &before) < 0) return -1;
    /* Text destinations may reuse compatible original text roles. The decoder
     * checks destination shape; this checks the exact original role.
     * A source field containing a reference has no literal view and fails. */
    return snag_binary_input_ref_resolve(&reference->target, &batch, reference->field, view);
}

static int
preflight_public(const struct replay_context *context,
    const struct snag_binary_public_value *value, size_t *bytes)
{
    bool referenced = value->source.first.sequence != 0u;
    if (referenced && ((!context->source_projection && !context->response_sequence) ||
        value->source.first.sequence <= context->response_sequence ||
        value->source.last_sequence >= context->sequence)) {
        return snag_errno(EINVAL);
    }
    /* Materialization must fit the existing literal-record projection.
     * Check fanout before retaining assembled text for individual items. */
    size_t size = referenced ? value->source.bytes : value->item.text.size;
    if (size > SNAG_MAX_EVENT_LINE - *bytes) return snag_errno(EFBIG);
    *bytes += size;
    return 0;
}

static int
resolve_public(const struct replay_context *context, const unsigned char turn[16],
    const unsigned char response[16], uint32_t cycle, struct snag_binary_public_value *item,
    struct snag_buf *text)
{
    if (!item->source.first.sequence) return 0;
    text->max = SNAG_MAX_EVENT_LINE;
    if (snag_binary_output_span_read(context->fd, &context->through, context->access,
            &item->source, turn, response, cycle, &item->item, text) < 0) return -1;
    item->item.text = (struct snag_binary_text){text->data, text->len};
    item->source = (struct snag_binary_output_span){0};
    return 0;
}

struct partial_fields {
    const unsigned char *turn, *response;
    uint32_t cycle;
    struct snag_binary_public_items *items;
};

static struct partial_fields
partial_fields(struct snag_binary_event *event)
{
    switch (event->kind) {
    case SNAG_BINARY_RESPONSE_INTERRUPTED:
        return (struct partial_fields){event->data.response_interrupted.turn,
            event->data.response_interrupted.response, event->data.response_interrupted.cycle,
            &event->data.response_interrupted.partial};
    case SNAG_BINARY_RESPONSE_FAILED:
        return (struct partial_fields){event->data.response_failed.turn,
            event->data.response_failed.response, event->data.response_failed.cycle,
            &event->data.response_failed.partial};
    case SNAG_BINARY_RESPONSE_OUTPUT_CORRECTION:
        return (struct partial_fields){event->data.response_correction.turn,
            event->data.response_correction.response, event->data.response_correction.cycle,
            &event->data.response_correction.partial};
    default:
        return (struct partial_fields){0};
    }
}

static int
project_partial(const struct replay_context *context, const struct snag_binary_record *record,
    const char **type, json_t **data)
{
    struct snag_binary_event event;
    if (snag_binary_event_decode(record, &event) < 0) return -1;
    struct partial_fields fields = partial_fields(&event);
    size_t offset = 0u, count = 0u, bytes = 0u;
    bool references = false;
    struct snag_binary_public_value value;
    int rc;
    while ((rc = snag_binary_public_items_next(fields.items, &offset, &value)) == 0) {
        if (preflight_public(context, &value, &bytes) < 0) return -1;
        references |= value.source.first.sequence != 0u;
        ++count;
    }
    if (rc < 0) return -1;
    if (!references) {
        return snag_binary_legacy_decode(record, type, data);
    }

    struct snag_binary_public_value *values = calloc(count, sizeof(*values));
    struct snag_buf *texts = calloc(count, sizeof(*texts));
    struct snag_buf items = {.max = SNAG_MAX_EVENT_LINE};
    struct snag_buf literal = {.max = SNAG_MAX_EVENT_LINE};
    rc = -1;
    if (!values || !texts) goto done;
    offset = 0u;
    for (size_t i = 0u; i < count; ++i) {
        if (snag_binary_public_items_next(fields.items, &offset, &values[i]) != 0) {
            goto done;
        }
        if (resolve_public(context, fields.turn, fields.response, fields.cycle,
            &values[i], &texts[i]) < 0) {
            goto done;
        }
    }
    if (snag_binary_public_items_encode(&items, values, count) < 0) goto done;
    *fields.items = (struct snag_binary_public_items){items.data, items.len};
    if (snag_binary_event_encode(&literal, &event) < 0) goto done;
    struct snag_binary_record resolved = *record;
    resolved.payload = literal.data;
    resolved.size = literal.len;
    resolved.version = snag_binary_event_version(event.kind);
    rc = snag_binary_legacy_decode(&resolved, type, data);
done:
    snag_buf_free(&literal);
    snag_buf_free(&items);
    if (texts) {
        for (size_t i = 0u; i < count; ++i) snag_buf_free(&texts[i]);
    }
    free(texts);
    free(values);
    return rc;
}

static int
project_graph(const struct replay_context *context, const struct snag_binary_record *record,
    const char **type, json_t **data)
{
    struct snag_binary_event event;
    if (snag_binary_event_decode(record, &event) < 0) return -1;
    struct snag_binary_response_complete *fields = &event.data.response_completed;
    bool forward_scan = context->source_projection && context->cache_host;
    size_t offset = 0u, count = 0u, bytes = 0u;
    bool references = false;
    struct snag_binary_graph_item value;
    int rc;
    while ((rc = snag_binary_graph_items_next(&fields->items, &offset, &value)) == 0) {
        if (value.kind == SNAG_BINARY_ITEM_TOOL_CALL) {
            size_t size = value.data.call.arguments.size;
            if (size > SNAG_MAX_EVENT_LINE - bytes) return snag_errno(EFBIG);
            bytes += size;
        } else {
            if (preflight_public(context, &value.data.output, &bytes) < 0) {
                return -1;
            }
            references |= value.data.output.source.first.sequence != 0u;
        }
        ++count;
    }
    if (rc < 0) return -1;
    if (!references) {
        if (forward_scan) {
            return snag_binary_response_complete_legacy(fields, type, data);
        }
        return snag_binary_legacy_decode(record, type, data);
    }

    struct snag_binary_graph_item *values = calloc(count, sizeof(*values));
    struct snag_buf *texts = calloc(count, sizeof(*texts));
    struct snag_buf items = {.max = SNAG_MAX_EVENT_LINE};
    struct snag_buf literal = {.max = SNAG_MAX_EVENT_LINE};
    rc = -1;
    if (!values || !texts) goto done;
    offset = 0u;
    for (size_t i = 0u; i < count; ++i) {
        if (snag_binary_graph_items_next(&fields->items, &offset, &values[i]) != 0) {
            goto done;
        }
        if (values[i].kind != SNAG_BINARY_ITEM_TOOL_CALL &&
            resolve_public(context, fields->turn, fields->response, fields->cycle,
                &values[i].data.output, &texts[i]) < 0) {
            goto done;
        }
    }
    if (snag_binary_graph_items_encode(&items, values, count) < 0 ||
        snag_binary_graph_items_decode(items.data, items.len, &fields->items) < 0 ||
        snag_binary_event_encode(&literal, &event) < 0) {
        goto done;
    }
    if (forward_scan) {
        /* Encoding above preserves the resolved record's size and validation. */
        rc = snag_binary_response_complete_legacy(fields, type, data);
        goto done;
    }
    struct snag_binary_record resolved = *record;
    resolved.payload = literal.data;
    resolved.size = literal.len;
    resolved.version = snag_binary_event_version(event.kind);
    rc = snag_binary_legacy_decode(&resolved, type, data);
done:
    snag_buf_free(&literal);
    snag_buf_free(&items);
    if (texts) {
        for (size_t i = 0u; i < count; ++i) snag_buf_free(&texts[i]);
    }
    free(texts);
    free(values);
    return rc;
}

static int
resolve_voice(const struct replay_context *context, const struct snag_binary_record *record,
    struct snag_binary_event *event)
{
    if (snag_binary_event_decode(record, event) < 0) return -1;
    struct snag_binary_voice_adopted *value = &event->data.voice_transfer_adopted;
    if (!value->native) return snag_errno(ENOTSUP);
    if (value->begin_seq >= context->sequence ||
        value->transfer.count > context->sequence - value->begin_seq) return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    int rc = snag_binary_checkpoint_batch_find(context->fd, &context->through, context->access,
        value->begin_seq, &scratch, &batch, &before);
    if (!rc) {
        /* Reducer-compatibility coordinates name the containing predecessor,
         * not a JSONL cut. Native consumers derive the exact decoded cut from
         * begin_seq; neither this offset nor digest is a per-record position. */
        value->begin_offset = before.end;
        memcpy(value->begin_sha256, before.digest, sizeof(value->begin_sha256));
        value->native = false;
    }
    snag_buf_free(&scratch);
    return rc;
}

int
snag_binary_checkpoint_voice_read(int fd, const struct snag_binary_anchor *anchor,
    const struct snag_binary_checkpoint_index *access,
    uint64_t sequence, const char *id, struct snag_voice_history_root *out)
{
    if (!anchor || !out || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
        sequence < 2u || sequence >= anchor->next_seq) return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    struct snag_binary_record record;
    struct snag_binary_event event;
    size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
    uint64_t found;
    int rc = snag_binary_checkpoint_batch_find(fd, anchor, access, sequence,
        &scratch, &batch, &before);
    if (rc < 0) goto done;
    while ((rc = snag_binary_record_next(&batch, &offset, &record, &found)) == 0) {
        if (found == sequence) break;
    }
    if (rc || record.kind != SNAG_BINARY_VOICE_TRANSFER_ADOPTED) {
        rc = snag_errno(EINVAL);
        goto done;
    }
    struct replay_context context = {.fd = fd, .through = *anchor, .sequence = sequence,
        .access = access};
    rc = resolve_voice(&context, &record, &event);
    if (rc < 0) goto done;
    const struct snag_binary_voice_adopted *value = &event.data.voice_transfer_adopted;
    char target[SNAG_ID_HEX_LEN + 1u];
    bytes_hex(target, value->transfer.target, sizeof(value->transfer.target));
    if (strcmp(target, id)) {
        rc = snag_errno(EINVAL);
        goto done;
    }
    struct snag_voice_history_root root = {.adopted_seq = sequence,
        .begin = {.offset = (int64_t)value->begin_offset, .next_seq = value->begin_seq}};
    bytes_hex(root.transfer_id, value->transfer.id, sizeof(value->transfer.id));
    bytes_hex(root.begin.prev_sha256, value->begin_sha256, sizeof(value->begin_sha256));
    *out = root;
done:
    snag_buf_free(&scratch);
    return rc;
}

static int
project_voice(const struct replay_context *context, const struct snag_binary_record *record,
    const char **type, json_t **data)
{
    struct snag_binary_event event;
    if (resolve_voice(context, record, &event) < 0) return -1;
    struct snag_buf literal = {.max = SNAG_MAX_EVENT_LINE};
    int rc = snag_binary_event_encode(&literal, &event);
    if (!rc) {
        struct snag_binary_record resolved = *record;
        resolved.payload = literal.data;
        resolved.size = literal.len;
        resolved.version = snag_binary_event_version(event.kind);
        rc = snag_binary_legacy_decode(&resolved, type, data);
    }
    snag_buf_free(&literal);
    return rc;
}

static int
project_host(struct replay_context *context, const struct snag_binary_record *record,
    const char **type, json_t **data)
{
    struct snag_binary_event event;
    if (snag_binary_event_decode(record, &event) < 0) return -1;
    const struct snag_binary_response_start *start = &event.data.response_started;
    if (!start->host_context.size || (!start->host_references && !context->cache_host))
        return snag_binary_legacy_decode(record, type, data);
    json_t *host = json_array();
    if (!host) return -1;
    struct snag_binary_host_source *next = NULL;
    if (context->cache_host) {
        size_t count = 0u;
        for (size_t i = 0u; i < 4u; ++i) count |= (size_t)start->host_context.data[i] << (8u * i);
        next = snag_binary_host_source_new(host, count);
        if (!next) {
            json_decref(host);
            return -1;
        }
    }
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch = {0};
    struct snag_binary_anchor before;
    struct snag_binary_text text;
    struct snag_binary_ref reference;
    size_t offset = 0u, index = 0u;
    size_t bytes = (size_t)(start->host_context.data - record->payload) + 4u;
    int rc, result = -1;
    while ((rc = snag_binary_host_next(start, &offset, &text, &reference)) == 0) {
        if (context->cancelled && context->cancelled(context->cancel_opaque)) {
            errno = ECANCELED;
            goto done;
        }
        json_t *item = NULL;
        if (reference.sequence) {
            if (reference.sequence >= context->sequence) {
                errno = EINVAL;
                goto done;
            }
            for (size_t i = 0u; context->host && i < context->host->count; ++i) {
                const struct snag_binary_ref *prior = &context->host->parts[i];
                if (prior->sequence == reference.sequence && prior->offset == reference.offset &&
                    prior->size == reference.size) {
                    item = json_incref(json_array_get(context->host->snapshot, i));
                    json_t *content = json_object_get(item, "content");
                    text = (struct snag_binary_text){
                        (const unsigned char *)json_string_value(content),
                        json_string_length(content)};
                    break;
                }
            }
            if (!item) {
                if ((!batch.count || reference.sequence < batch.first_seq ||
                     reference.sequence - batch.first_seq >= batch.count) &&
                    snag_binary_checkpoint_batch_find(context->fd, &context->through,
                        context->access, reference.sequence, &scratch, &batch, &before) < 0) {
                    goto done;
                }
                if (snag_binary_host_ref_resolve(&reference, &batch, &text) < 0) goto done;
            }
        } else {
            reference = (struct snag_binary_ref){context->sequence,
                (uint32_t)(text.data - record->payload), (uint32_t)text.size};
        }
        /* Preserve the existing expanded event bound through references. */
        if (bytes > SNAG_MAX_EVENT_LINE - 5u || text.size > SNAG_MAX_EVENT_LINE - bytes - 5u) {
            json_decref(item);
            errno = EOVERFLOW;
            goto done;
        }
        bytes += 5u + text.size;
        if (!item) item = json_pack("{s:s,s:o}", "role", "user", "content",
            json_stringn((const char *)text.data, text.size));
        if (!item || json_array_append_new(host, item) < 0) goto done;
        if (next) next->parts[index] = reference;
        ++index;
    }
    if (rc != 1 || (next && index != next->count) ||
        snag_binary_response_start_legacy(start, host, data) < 0) goto done;
    *type = "response_started";
    if (context->cache_host) {
        snag_binary_host_source_release(context->host);
        context->host = next;
        next = NULL;
    }
    result = 0;
 done:
    snag_binary_host_source_release(next);
    snag_buf_free(&scratch);
    json_decref(host);
    return result;
}

static int
project_record(struct replay_context *context, const struct snag_session *state,
    const struct snag_binary_record *record, const char **type, json_t **data)
{
    if (record->kind == SNAG_BINARY_TOOL_FINISHED || record->kind == SNAG_BINARY_PROCESS_CLOSED) {
        struct snag_binary_event event;
        if (snag_binary_event_decode(record, &event) < 0) return -1;
        const struct snag_binary_tool_result *result = event.kind == SNAG_BINARY_TOOL_FINISHED ?
            &event.data.tool_finished.result : &event.data.process_closed.result;
        if (result->has_output_ref) {
            if (!result->output_ref.native) return snag_errno(ENOTSUP);
            /* The verified prefix is gapless. A half-open range may end at
             * this record, but may not include its own result or a later one.
             * Presentation coordinates stay unchanged; they are not I/O hints. */
            if (result->output_ref.end_sequence > context->sequence) return snag_errno(EINVAL);
        }
    }
    if (record->kind == SNAG_BINARY_RESPONSE_STARTED)
        return project_host(context, record, type, data);
    if (record->kind == SNAG_BINARY_VOICE_TRANSFER_ADOPTED)
        return project_voice(context, record, type, data);
    if (record->kind == SNAG_BINARY_RESPONSE_INTERRUPTED ||
        record->kind == SNAG_BINARY_RESPONSE_FAILED ||
        record->kind == SNAG_BINARY_RESPONSE_OUTPUT_CORRECTION) {
        return project_partial(context, record, type, data);
    }
    if (record->kind == SNAG_BINARY_RESPONSE_COMPLETED) {
        return project_graph(context, record, type, data);
    }
    bool embedded = record->kind == SNAG_BINARY_IRC_ADMITTED;
    if (!embedded && record->kind != SNAG_BINARY_INPUT_RECEIVED &&
        record->kind != SNAG_BINARY_INPUT_TIMER_RECEIVED &&
        record->kind != SNAG_BINARY_FUTURE_TURN_QUEUED &&
        record->kind != SNAG_BINARY_STEERING_ADDED &&
        record->kind != SNAG_BINARY_IRC_REPLY_REMINDER &&
        record->kind != SNAG_BINARY_FUTURE_TURN_EDITED && record->kind != SNAG_BINARY_TURN_STARTED)
        return snag_binary_legacy_decode(record, type, data);
    struct snag_binary_event event, outer;
    if (snag_binary_event_decode(record, &event) < 0) return -1;
    if (embedded) {
        outer = event;
        if (outer.data.irc_admitted.input.kind != SNAG_BINARY_INPUT_RECEIVED &&
            outer.data.irc_admitted.input.kind != SNAG_BINARY_STEERING_ADDED)
            return snag_binary_legacy_decode(record, type, data);
        if (snag_binary_event_decode(&outer.data.irc_admitted.input, &event) < 0) return -1;
    }
    struct input_fields fields = input_fields(&event);
    struct snag_binary_voice_source *voice = event.kind == SNAG_BINARY_FUTURE_TURN_QUEUED &&
        event.data.queued.has_voice ? &event.data.queued.voice : NULL;
    if (!fields.text_ref->field && !fields.content_ref->field &&
        (!fields.instructions_ref || !fields.instructions_ref->field) &&
        (!voice || (!voice->transcript_ref.field && !voice->request_ref.field))) {
        return snag_binary_legacy_decode(record, type, data);
    }
    struct snag_binary_turn_start *turn = event.kind == SNAG_BINARY_TURN_STARTED ?
        &event.data.started : NULL;
    if (turn && !context->source_projection) {
        bool queued = turn->origin == SNAG_BINARY_TURN_QUEUED;
        if (turn->origin == SNAG_BINARY_TURN_GOAL) {
            /* Goal turns are host-generated, with no input receipt. Current
             * goal authority is independent of the canonical field source;
             * the strict reducer also checks the fixed prompt and no content. */
            if (snag_goals_status(state) != SNAG_GOAL_ACTIVE || state->pending_input)
                return snag_errno(EINVAL);
        } else if (queued) {
            char queue_id[SNAG_ID_HEX_LEN + 1u];
            bytes_hex(queue_id, turn->queue_id, sizeof(turn->queue_id));
            if (!state->pending_queue_count ||
                context->sources.queue_count != state->pending_queue_count ||
                strcmp(queue_id, state->pending_queue[0].queue_id) ||
                turn->queue_seq != state->pending_queue[0].seq ||
                context->sources.queue[0].creation != turn->queue_seq) return snag_errno(EINVAL);
        } else if (!state->pending_input || !context->sources.input) {
            return snag_errno(EINVAL);
        }
    }

    struct snag_buf text = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf content = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf instructions = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf transcript = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf request = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf literal = {.max = SNAG_MAX_EVENT_LINE};
    struct snag_buf enclosing = {.max = SNAG_MAX_EVENT_LINE};
    const unsigned char *view;
    int rc = -1;
    if (fields.text_ref->field) {
        if (read_input_field(context, context->source_projection ? NULL : turn, fields.text_ref,
                SNAG_BINARY_INPUT_TEXT, &text, &view) < 0) goto done;
        *fields.text = (struct snag_binary_text){view, fields.text_ref->target.size};
        *fields.text_ref = (struct snag_binary_input_reference){0};
    }
    if (fields.content_ref->field) {
        if (read_input_field(context, context->source_projection ? NULL : turn, fields.content_ref,
                SNAG_BINARY_INPUT_CONTENT, &content, &view) < 0 ||
            snag_binary_content_decode(view, fields.content_ref->target.size,
                fields.content) < 0) goto done;
        *fields.content_ref = (struct snag_binary_input_reference){0};
    }
    if (fields.instructions_ref && fields.instructions_ref->field) {
        if (read_input_field(context, context->source_projection ? NULL : turn,
                fields.instructions_ref,
                SNAG_BINARY_INPUT_INSTRUCTIONS, &instructions, &view) < 0 ||
            snag_binary_instructions_decode(view, fields.instructions_ref->target.size,
                fields.instructions) < 0) goto done;
        *fields.instructions_ref = (struct snag_binary_input_reference){0};
    }
    if (voice && voice->transcript_ref.field) {
        if (read_input_field(context, NULL, &voice->transcript_ref,
                SNAG_BINARY_INPUT_VOICE_TRANSCRIPT, &transcript, &view) < 0) goto done;
        voice->transcript = (struct snag_binary_text){view, voice->transcript_ref.target.size};
        voice->transcript_ref = (struct snag_binary_input_reference){0};
    }
    if (voice && voice->request_ref.field) {
        if (read_input_field(context, NULL, &voice->request_ref,
                SNAG_BINARY_INPUT_VOICE_REQUEST, &request, &view) < 0) goto done;
        voice->request = (struct snag_binary_text){view, voice->request_ref.target.size};
        voice->request_ref = (struct snag_binary_input_reference){0};
    }
    /* Revalidate hydrated fields without borrowing the source's receipt
     * metadata or authority. These temporary bytes are never persisted. */
    if (snag_binary_event_encode(&literal, &event) < 0) goto done;
    struct snag_binary_record resolved = *record;
    resolved.payload = literal.data;
    resolved.size = literal.len;
    resolved.version = snag_binary_event_version(event.kind);
    if (embedded) {
        outer.data.irc_admitted.input.payload = literal.data;
        outer.data.irc_admitted.input.size = literal.len;
        outer.data.irc_admitted.input.version = resolved.version;
        if (snag_binary_event_encode(&enclosing, &outer) < 0) goto done;
        resolved.payload = enclosing.data;
        resolved.size = enclosing.len;
        resolved.version = snag_binary_event_version(outer.kind);
    }
    rc = snag_binary_legacy_decode(&resolved, type, data);
 done:
    snag_buf_free(&enclosing);
    snag_buf_free(&literal);
    snag_buf_free(&request);
    snag_buf_free(&transcript);
    snag_buf_free(&instructions);
    snag_buf_free(&content);
    snag_buf_free(&text);
    return rc;
}

int
snag_binary_checkpoint_record_project(int fd, const struct snag_binary_anchor *through,
    const struct snag_binary_checkpoint_index *access, const struct snag_binary_record *record,
    uint64_t sequence, struct snag_binary_host_source **host, const char **type, json_t **out)
{
    if (fd < 0 || !through || !record || !sequence || sequence >= through->next_seq ||
        !type || !out) return snag_errno(EINVAL);
    const char *name;
    json_t *data = NULL;
    int rc;
    if (record->kind == SNAG_BINARY_CHECKPOINT_RECEIPT) {
        struct snag_binary_checkpoint_receipt receipt;
        rc = snag_binary_checkpoint_receipt_decode(record, &receipt);
        if (rc < 0) return -1;
        name = "session_checkpoint";
        data = json_object();
    } else if (record->kind == SNAG_BINARY_LEGACY_CHECKPOINT) {
        struct snag_binary_legacy_checkpoint marker;
        rc = snag_binary_legacy_checkpoint_decode(record, &marker);
        if (rc < 0) return -1;
        name = "session_checkpoint";
        data = json_object();
    } else if (record->flags) {
        if (record->flags != SNAG_BINARY_RECORD_OPTIONAL ||
            snag_binary_event_name((enum snag_binary_kind)record->kind)) return snag_errno(EINVAL);
        return 1;
    } else {
        struct replay_context context = {.fd = fd, .through = *through,
            .sequence = sequence, .access = access, .source_projection = true,
            .cache_host = host != NULL, .host = host ? *host : NULL};
        rc = project_record(&context, NULL, record, &name, &data);
        if (host) *host = context.host;
        if (rc < 0) return -1;
    }
    if (!data) return snag_errno(ENOMEM);
    *type = name;
    *out = data;
    return 0;
}

int
snag_binary_checkpoint_projection_read(int fd, const struct snag_binary_anchor *through,
    const struct snag_binary_checkpoint_index *access, uint64_t wanted,
    const char **type, json_t **out)
{
    if (fd < 0 || !through || !wanted || wanted >= through->next_seq || !type || !out)
        return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    int rc = snag_binary_checkpoint_batch_find(fd, through, access, wanted,
        &scratch, &batch, &before);
    if (rc < 0) goto done;
    struct snag_binary_record record;
    size_t cursor = SNAG_BINARY_BATCH_HEADER_SIZE;
    uint64_t sequence;
    while ((rc = snag_binary_record_next(&batch, &cursor, &record, &sequence)) == 0) {
        if (sequence != wanted) continue;
        bool marker = record.kind == SNAG_BINARY_CHECKPOINT_RECEIPT ||
            record.kind == SNAG_BINARY_LEGACY_CHECKPOINT;
        if (record.flags != (marker ? SNAG_BINARY_RECORD_OPTIONAL : 0u)) {
            rc = snag_errno(EINVAL);
            goto done;
        }
        rc = snag_binary_checkpoint_record_project(fd, through, access, &record,
            wanted, NULL, type, out);
        goto done;
    }
    if (rc > 0) rc = snag_errno(EINVAL);
done:
    snag_buf_free(&scratch);
    return rc;
}

int
snag_binary_checkpoint_receipt_read(int fd, const struct snag_binary_anchor *anchor,
    const struct snag_binary_checkpoint_index *access, uint64_t wanted, enum snag_binary_kind kind,
    json_t **out, uint64_t *timestamp)
{
    if (fd < 0 || !anchor || !wanted || wanted >= anchor->next_seq || !out || !timestamp ||
        (kind != SNAG_BINARY_INPUT_RECEIVED && kind != SNAG_BINARY_FUTURE_TURN_QUEUED &&
         kind != SNAG_BINARY_FUTURE_TURN_EDITED && kind != SNAG_BINARY_STEERING_ADDED))
        return snag_errno(EINVAL);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor before;
    json_t *data = NULL;
    int rc = snag_binary_checkpoint_batch_find(fd, anchor, access, wanted,
        &scratch, &batch, &before);
    if (rc < 0) goto done;
    struct snag_binary_record record;
    size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
    uint64_t sequence;
    while ((rc = snag_binary_record_next(&batch, &offset, &record, &sequence)) == 0) {
        if (sequence != wanted) continue;
        struct snag_binary_event event;
        rc = snag_errno(EINVAL);
        if (record.flags || snag_binary_event_decode(&record, &event) != 0) goto done;
        bool embedded = event.kind == SNAG_BINARY_IRC_ADMITTED;
        enum snag_binary_kind found = embedded ?
            event.data.irc_admitted.input.kind : event.kind;
        if (!embedded && kind == SNAG_BINARY_STEERING_ADDED &&
            found == SNAG_BINARY_RESPONSE_OUTPUT_CORRECTION) {
            /* The reducer creates steering from this prompt, not its partial
             * public snapshot. Those spans belong to provider/history state. */
            const struct snag_binary_response_correction *value = &event.data.response_correction;
            char turn[SNAG_ID_HEX_LEN + 1u], id[SNAG_ID_HEX_LEN + 1u];
            bytes_hex(turn, value->turn, sizeof(value->turn));
            bytes_hex(id, value->correction, sizeof(value->correction));
            data = json_pack("{s:s,s:s,s:o}", "turn_id", turn, "steering_id", id,
                "text", json_stringn((const char *)value->text.data, value->text.size));
            if (!data) {
                snag_errno(ENOMEM);
                goto done;
            }
            *out = json_incref(data);
            *timestamp = record.timestamp_ms;
            rc = 0;
            goto done;
        }
        if (found != kind && !(kind == SNAG_BINARY_INPUT_RECEIVED &&
            found == SNAG_BINARY_INPUT_TIMER_RECEIVED) && !(kind == SNAG_BINARY_STEERING_ADDED &&
            found == SNAG_BINARY_IRC_REPLY_REMINDER)) goto done;
        struct replay_context context = {.fd = fd, .through = *anchor, .sequence = wanted,
            .access = access};
        const char *type;
        if (project_record(&context, NULL, &record, &type, &data) < 0) goto done;
        json_t *receipt = embedded ? json_object_get(data,
            kind == SNAG_BINARY_INPUT_RECEIVED ? "input" : "steering") : data;
        if (!json_is_object(receipt)) {
            snag_errno(EINVAL);
            goto done;
        }
        *out = json_incref(receipt);
        *timestamp = record.timestamp_ms;
        rc = 0;
        goto done;
    }
    if (rc > 0) rc = snag_errno(EINVAL);
done:
    json_decref(data);
    snag_buf_free(&scratch);
    return rc;
}

static bool
recovery_idle(const struct snag_session *state)
{
    return !state->context_recovery_seq && !state->delete_requested &&
        !state->active_turn && !state->pending_input && !state->response_open &&
        !state->pending_queue_count && !state->queue_armed && !state->pending_steering_count &&
        !state->pending_controls && !state->started_controls && !state->pending_call_count &&
        !state->process_count && !state->active_compact_id[0] && !state->cancel_requested &&
        !state->irc_sleep_until_ms && !state->timer_id[0] && !json_object_size(state->timers) &&
        !json_array_size(state->download_queue) && snag_goals_status(state) != SNAG_GOAL_ACTIVE;
}

static bool
recovery_cut_matches(const json_t *cut, uint64_t seq, int64_t end, const char *digest)
{
    uint64_t saved_seq, saved_end;
    const char *saved_digest = snag_json_bounded_string(json_object_get(cut, "sha256"),
        SNAG_SHA256_HEX_LEN);
    return end > 0 && snag_json_integer_u64(cut, "seq", &saved_seq) == 0 &&
        snag_json_integer_u64(cut, "end", &saved_end) == 0 && saved_seq == seq &&
        saved_end == (uint64_t)end && saved_digest && !strcmp(saved_digest, digest);
}

static int
reduce_recovery_boundary(struct snag_session *state, const json_t *data, uint64_t sequence,
    char *error, size_t error_size)
{
    if (!recovery_idle(state) || strcmp(snag_json_string(data, "session"), state->id) ||
        !recovery_cut_matches(json_object_get(data, "cut"), sequence - 1u,
            state->log_end, state->prev_sha256))
        return snag_fail(error, error_size, ENOTSUP, "recovery boundary is not at a settled cut");
    state->context_recovery_seq = sequence;
    return 0;
}

static int
reduce_record(struct replay_context *context, struct snag_session *state,
    const struct snag_binary_record *record,
    uint64_t sequence, char *error, size_t error_size)
{
    if (record->kind == SNAG_BINARY_LEGACY_CHECKPOINT) {
        struct snag_binary_legacy_checkpoint checkpoint;
        if (snag_binary_legacy_checkpoint_decode(record, &checkpoint) < 0) {
            return snag_fail(error, error_size, errno, "invalid legacy checkpoint marker");
        }
        return 0;
    }
    if (record->kind == SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY) {
        const char *type = NULL;
        json_t *data = NULL;
        if (record->active_time || snag_binary_legacy_decode(record, &type, &data) != 0)
            return snag_fail(error, error_size, ENOTSUP, "invalid required recovery boundary");
        int rc = reduce_recovery_boundary(state, data, sequence, error, error_size);
        if (!rc && context->fn) {
            state->next_seq = sequence + 1u;
            rc = context->fn(context->opaque, state, sequence, type, data, error, error_size);
        }
        json_decref(data);
        return rc;
    }
    if (record->flags & SNAG_BINARY_RECORD_OPTIONAL) {
        if (snag_binary_event_name((enum snag_binary_kind)record->kind))
            return snag_fail(error, error_size, EINVAL, "semantic record marked optional");
        return 0;
    }
    const char *type = NULL;
    json_t *data = NULL;
    if (project_record(context, state, record, &type, &data) < 0)
        return snag_fail(error, error_size, errno,
            "cannot project native record %llu (kind %u, version %u)",
            (unsigned long long)sequence, record->kind, record->version);
    int rc = snag_store_reduce_timed_event(state, type, data, sequence,
        record->active_time ? &record->active_ms : NULL, error, error_size);
    if (rc == 0 && snag_binary_checkpoint_sources_step(&context->sources,
        state, record, sequence, data) < 0) {
        rc = snag_fail(error, error_size, errno, "native provenance does not match replay");
    }
    context->response_sequence = state->response_open ? context->sources.response_start : 0u;
    if (rc == 0 && context->fn) {
        state->next_seq = sequence + 1u;
        rc = context->fn(context->opaque, state, sequence, type, data, error, error_size);
    }
    json_decref(data);
    return rc;
}

static int
replay_cancelled(const struct replay_context *context, char *error, size_t error_size)
{
    if (context->cancelled && context->cancelled(context->cancel_opaque)) {
        return snag_fail(error, error_size, ECANCELED, "native suffix reduction cancelled");
    }
    return 0;
}

static int
replay_batches(struct replay_context *context, struct snag_session *state,
    const struct snag_binary_identity *identity, struct snag_binary_anchor *position,
    uint64_t boundary, struct snag_binary_recovery *recovery, char *error, size_t error_size)
{
    struct snag_binary_anchor anchor = *position;
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    int rc = -1;
    for (;;) {
        recovery->problem_seq = anchor.next_seq;
        recovery->problem_start = anchor.end;
        recovery->problem_end = boundary;
        struct snag_binary_batch batch;
        struct snag_binary_anchor next;
        if (replay_cancelled(context, error, error_size) < 0) goto done;
        int read = snag_binary_batch_read(context->fd, boundary, &anchor,
            &scratch, &batch, &next);
        if (read < 0) {
            snag_fail(error, error_size, errno, "invalid native batch at byte %llu",
                (unsigned long long)anchor.end);
            goto done;
        }
        if (read == 1) {
            if (anchor.next_seq == 1u) {
                snag_fail(error, error_size, EINVAL, "native journal has no committed creation");
                goto done;
            }
            break;
        }
        size_t cursor = SNAG_BINARY_BATCH_HEADER_SIZE;
        context->through = next;
        for (uint32_t i = 0u; i < batch.count; ++i) {
            struct snag_binary_record record;
            uint64_t sequence;
            recovery->problem_seq = batch.first_seq + i;
            recovery->problem_start = anchor.end;
            recovery->problem_end = next.end;
            if (replay_cancelled(context, error, error_size) < 0) goto done;
            if (snag_binary_record_next(&batch, &cursor, &record, &sequence) != 0) {
                snag_fail(error, error_size, EINVAL, "invalid verified native record");
                goto done;
            }
            if (record.kind == SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY) {
                recovery->crossed_recovery_boundary = true;
                if (batch.count != 1u || next.turns != anchor.turns) {
                    snag_fail(error, error_size, ENOTSUP, "recovery boundary must stand alone");
                    goto done;
                }
            }
            if (sequence == 1u && (record.kind != SNAG_BINARY_SESSION_CREATED || record.flags ||
                record.timestamp_ms != identity->created_ms)) {
                snag_fail(error, error_size, EINVAL, "native creation does not match its header");
                goto done;
            }
            state->next_seq = sequence;
            state->last_time_ms = record.timestamp_ms;
            context->sequence = sequence;
            if (reduce_record(context, state, &record, sequence, error, error_size) < 0) {
                goto done;
            }
        }
        if (next.turns != state->turn_count) {
            recovery->problem_start = anchor.end;
            recovery->problem_end = next.end;
            snag_fail(error, error_size, EINVAL, "native batch turn count does not match replay");
            goto done;
        }
        state->next_seq = next.next_seq;
        state->log_end = (int64_t)next.end;
        bytes_hex(state->prev_sha256, next.digest, sizeof(next.digest));
        anchor = next;
        *position = anchor;
        recovery->verified = anchor;
        ++recovery->batches;
    }
    rc = 0;
done:
    snag_buf_free(&scratch);
    return rc;
}

static void
normalize_sources(struct snag_binary_checkpoint_sources *sources)
{
    if (!sources->process_count) {
        free(sources->processes);
        sources->processes = NULL;
    }
    if (!sources->queue_count) {
        free(sources->queue);
        sources->queue = NULL;
    }
    if (!sources->download_count) {
        free(sources->downloads);
        sources->downloads = NULL;
    }
}

static int
reconcile_binary(struct snag_session *source, struct snag_session *restored,
    const struct snag_binary_anchor *prefix, snag_session_event_fn fn, void *opaque,
    struct snag_binary_recovery *recovery, struct snag_binary_checkpoint_sources *sources,
    char *error, size_t error_size)
{
    if (!source || !restored || source == restored || !recovery || source->log_fd < 0 ||
        (source->lock_fd < 0 && (!prefix || !source->snapshot_read_only)) ||
        source->pending_log || restored->dir_fd >= 0 ||
        restored->log_fd >= 0 || restored->lock_fd >= 0 || restored->pending_log ||
        !snag_hex_is_lower(source->id, SNAG_ID_HEX_LEN)) {
        return snag_fail(error, error_size, EINVAL,
            "invalid locked native replay source/destination");
    }
    snag_file_info before, after;
    if (snag_fstat(source->log_fd, &before) < 0 || !S_ISREG(before.st_mode) || before.st_size < 0)
        return snag_fail(error, error_size, EINVAL, "cannot inspect native source");
    uint64_t boundary = (uint64_t)before.st_size;
    /* Copy before clearing recovery: prefix may be its previous verified anchor. */
    struct snag_binary_anchor expected = {0};
    if (prefix) {
        expected = *prefix;
        if (expected.end < SNAG_BINARY_HEADER_SIZE || expected.end > boundary)
            return snag_fail(error, error_size, EINVAL, "native prefix lies outside the source");
        boundary = expected.end;
    }
    *recovery = (struct snag_binary_recovery){.problem_seq = 1u, .problem_end = boundary};
    struct snag_binary_identity identity;
    struct snag_binary_anchor anchor;
    if (read_identity(source->log_fd, boundary, &identity, &anchor) < 0)
        return snag_fail(error, error_size, errno, "invalid or incomplete native journal header");
    char id[SNAG_ID_HEX_LEN + 1u];
    bytes_hex(id, identity.id, sizeof(identity.id));
    if (strcmp(id, source->id))
        return snag_fail(error, error_size, EINVAL, "native journal session identity mismatch");
    recovery->verified = anchor;
    struct snag_session *state = malloc(sizeof(*state));
    if (!state) return snag_errno(ENOMEM);
    snag_session_init(state);
    memcpy(state->id, id, sizeof(state->id));
    state->goal_work_enabled = (identity.required_read & SNAG_BINARY_FEATURE_GOAL_WORK) != 0u;
    struct replay_context context = {.fd = source->log_fd, .fn = fn, .opaque = opaque,
        .cache_host = true};
    int rc = -1;
    if (replay_batches(&context, state, &identity, &anchor, boundary, recovery,
        error, error_size) < 0) goto done;
    if (prefix && (anchor.end != expected.end || anchor.next_seq != expected.next_seq ||
        anchor.previous != expected.previous || anchor.turns != expected.turns ||
        memcmp(anchor.digest, expected.digest, sizeof(anchor.digest)))) {
        snag_fail(error, error_size, EINVAL, "native prefix does not match its committed boundary");
        goto done;
    }
    bool inspected = snag_fstat(source->log_fd, &after) == 0;
    bool stable = inspected && (prefix ?
        snag_store_binary_prefix_stable(source, &before, &after) :
        snag_file_unchanged(&before, &after));
    if (!stable) {
        recovery->problem_seq = 1u;
        recovery->problem_start = 0u;
        recovery->problem_end = boundary;
        snag_fail(error, error_size, EAGAIN, "native source changed during replay");
        goto done;
    }
    recovery->incomplete_tail_bytes = boundary - anchor.end;
    recovery->problem_seq = 0u;
    recovery->problem_start = recovery->problem_end = 0u;
    snag_session_close(restored);
    *restored = *state;
    normalize_sources(&context.sources);
    if (sources) {
        snag_binary_checkpoint_sources_free(sources);
        *sources = context.sources;
        context.sources = (struct snag_binary_checkpoint_sources){0};
    }
    rc = 0;
 done:
    if (rc < 0) snag_session_close(state);
    free(state);
    snag_binary_checkpoint_sources_free(&context.sources);
    snag_binary_host_source_release(context.host);
    return rc;
}

int
snag_store_reconcile_binary(struct snag_session *source, struct snag_session *restored,
    snag_session_event_fn fn, void *opaque, struct snag_binary_recovery *recovery,
    struct snag_binary_checkpoint_sources *sources, char *error, size_t error_size)
{
    return reconcile_binary(source, restored, NULL, fn, opaque, recovery, sources,
        error, error_size);
}

int
snag_store_reconcile_binary_prefix(struct snag_session *source, struct snag_session *restored,
    const struct snag_binary_anchor *prefix, snag_session_event_fn fn, void *opaque,
    struct snag_binary_recovery *recovery, struct snag_binary_checkpoint_sources *sources,
    char *error, size_t error_size)
{
    if (!prefix) return snag_fail(error, error_size, EINVAL, "missing native prefix boundary");
    return reconcile_binary(source, restored, prefix, fn, opaque, recovery, sources,
        error, error_size);
}

static int
reduce_binary_suffix(struct snag_session *source, struct snag_session *state,
    const struct snag_binary_anchor *start, const struct snag_binary_anchor *stop,
    const struct snag_binary_checkpoint_index *access, snag_session_event_fn fn, void *opaque,
    bool (*cancelled)(void *opaque), void *cancel_opaque, struct snag_binary_recovery *recovery,
    struct snag_binary_checkpoint_sources *sources, char *error, size_t error_size)
{
    if (!source || !state || source == state || !start || !recovery || !sources ||
        source->log_fd < 0 || (source->lock_fd < 0 && !source->snapshot_read_only) ||
        source->pending_log ||
        state->dir_fd >= 0 || state->log_fd >= 0 || state->lock_fd >= 0 || state->pending_log ||
        state->on_commit || state->on_commit_free || state->on_commit_opaque ||
        state->on_checkpoint || state->checkpoint_context || state->checkpoint_state ||
        !state->format_version || !snag_hex_is_lower(source->id, SNAG_ID_HEX_LEN) ||
        start->next_seq <= 1u || start->end < SNAG_BINARY_HEADER_SIZE ||
        state->next_seq != start->next_seq || state->log_end < 0 ||
        (uint64_t)state->log_end != start->end || state->turn_count != start->turns ||
        sources->process_count != state->process_count ||
        sources->queue_count != state->pending_queue_count ||
        sources->download_count != json_array_size(state->download_queue) ||
        (sources->process_count && !sources->processes) ||
        (sources->queue_count && !sources->queue) ||
        (sources->download_count && !sources->downloads) ||
        (state->response_open && (!sources->response_start ||
            sources->response_start >= start->next_seq))) {
        return snag_fail(error, error_size, EINVAL, "invalid provisional native suffix state");
    }
    /* Copy first: start may alias the caller's previous recovery.verified. */
    struct snag_binary_anchor anchor = *start, root;
    struct snag_binary_anchor expected = stop ? *stop : (struct snag_binary_anchor){0};
    if (stop && (expected.end < anchor.end || expected.next_seq < anchor.next_seq ||
        expected.turns < anchor.turns || expected.previous < anchor.previous ||
        expected.turns >= expected.next_seq || expected.previous >= expected.end)) {
        return snag_fail(error, error_size, EINVAL, "invalid native suffix stop boundary");
    }
    if (access && (access->tree.count != anchor.next_seq - 1u ||
        access->boundary.end != anchor.end || access->boundary.next_seq != anchor.next_seq ||
        access->boundary.turns != anchor.turns || access->boundary.previous != anchor.previous ||
        memcmp(access->boundary.digest, anchor.digest, sizeof(anchor.digest)))) {
        return snag_fail(error, error_size, EINVAL, "native suffix access boundary mismatch");
    }
    *recovery = (struct snag_binary_recovery){.verified = anchor,
        .problem_seq = anchor.next_seq, .problem_start = anchor.end};
    snag_file_info before, after;
    if (snag_fstat(source->log_fd, &before) < 0 || !S_ISREG(before.st_mode) ||
        before.st_size < 0 || anchor.end > (uint64_t)before.st_size)
        return snag_fail(error, error_size, EINVAL, "cannot inspect native suffix source");
    uint64_t boundary = stop ? expected.end : (uint64_t)before.st_size;
    if (boundary > (uint64_t)before.st_size) {
        return snag_fail(error, error_size, EINVAL, "native suffix stop lies outside the source");
    }
    recovery->problem_end = boundary;
    struct snag_binary_identity identity;
    if (read_identity(source->log_fd, boundary, &identity, &root) < 0)
        return snag_fail(error, error_size, errno, "invalid native suffix source header");
    char id[SNAG_ID_HEX_LEN + 1u], hash[65];
    bytes_hex(id, identity.id, sizeof(identity.id));
    bytes_hex(hash, anchor.digest, sizeof(anchor.digest));
    bool goal_work = (identity.required_read & SNAG_BINARY_FEATURE_GOAL_WORK) != 0u;
    if (strcmp(id, source->id) || strcmp(id, state->id) || strcmp(hash, state->prev_sha256) ||
        state->goal_work_enabled != goal_work ||
        (access && (access->identity.created_ms != identity.created_ms ||
            memcmp(access->identity.id, identity.id, sizeof(identity.id))))) {
        return snag_fail(error, error_size, EINVAL, "native suffix identity/boundary mismatch");
    }
    struct replay_context context = {.fd = source->log_fd, .fn = fn, .opaque = opaque,
        .cache_host = true, .sequence = anchor.next_seq - 1u, .through = anchor,
        .sources = *sources,
        .access = access, .cancelled = cancelled, .cancel_opaque = cancel_opaque,
        .response_sequence = state->response_open ? sources->response_start : 0u};
    context.sources.process_capacity = sources->process_count;
    context.sources.queue_capacity = sources->queue_count;
    context.sources.download_capacity = sources->download_count;
    *sources = (struct snag_binary_checkpoint_sources){0};
    int rc = replay_batches(&context, state, &identity, &anchor, boundary, recovery,
        error, error_size);
    /* Return ownership even on failure: this candidate is disposable, not the
     * caller's adopted session. Nothing dispatches or repairs the source. */
    *sources = context.sources;
    if (rc == 0 && stop && (anchor.end != expected.end || anchor.next_seq != expected.next_seq ||
        anchor.turns != expected.turns || anchor.previous != expected.previous ||
        memcmp(anchor.digest, expected.digest, sizeof(anchor.digest)))) {
        rc = snag_fail(error, error_size, EINVAL, "native suffix stop does not match replay");
    }
    if (rc == 0) rc = replay_cancelled(&context, error, error_size);
    if (rc == 0 && (snag_fstat(source->log_fd, &after) < 0 ||
        !(stop ? snag_store_binary_prefix_stable(source, &before, &after) :
                 snag_file_unchanged(&before, &after)))) {
        rc = snag_fail(error, error_size, EAGAIN, "native source changed during suffix replay");
    }
    if (rc == 0) {
        normalize_sources(sources);
        recovery->incomplete_tail_bytes = boundary - anchor.end;
        recovery->problem_seq = recovery->problem_start = recovery->problem_end = 0u;
    }
    snag_binary_host_source_release(context.host);
    return rc;
}

int
snag_store_reduce_binary_suffix(struct snag_session *source, struct snag_session *state,
    const struct snag_binary_anchor *start, snag_session_event_fn fn, void *opaque,
    struct snag_binary_recovery *recovery, struct snag_binary_checkpoint_sources *sources,
    char *error, size_t error_size)
{
    return reduce_binary_suffix(source, state, start, NULL, NULL, fn, opaque, NULL, NULL,
        recovery, sources, error, error_size);
}

int
snag_store_reduce_binary_suffix_prefix(struct snag_session *source, struct snag_session *state,
    const struct snag_binary_anchor *start, const struct snag_binary_anchor *stop,
    const struct snag_binary_checkpoint_index *access, snag_session_event_fn fn, void *opaque,
    bool (*cancelled)(void *opaque), void *cancel_opaque, struct snag_binary_recovery *recovery,
    struct snag_binary_checkpoint_sources *sources, char *error, size_t error_size)
{
    if (!stop) {
        return snag_fail(error, error_size, EINVAL, "missing native suffix stop boundary");
    }
    if (!access) {
        return snag_fail(error, error_size, ENOTSUP, "native suffix access unavailable");
    }
    return reduce_binary_suffix(source, state, start, stop, access, fn, opaque, cancelled,
        cancel_opaque, recovery, sources, error, error_size);
}

struct recovery_origin {
    uint64_t initial_seq;
    const char *request;
    const char *session;
    const char *predecessor;
    const json_t *startup;
    uint16_t previous_kind;
    bool first_input;
    bool matched;
};

static bool
recovery_origin_read(const json_t *event, const json_t *origin, struct recovery_origin *out)
{
    const char *role = snag_json_string(event, "role");
    out->session = snag_json_string(event, "session");
    out->predecessor = snag_json_string(event, "predecessor");
    if (!strcmp(role, "lead")) {
        out->request = snag_json_bounded_string(json_object_get(origin, "id"), SNAG_ID_HEX_LEN);
        return snag_json_exact_keys(origin, "seq id") && out->request &&
            snag_hex_is_lower(out->request, SNAG_ID_HEX_LEN) &&
            snag_json_integer_u64(origin, "seq", &out->initial_seq) == 0 && out->initial_seq > 1u;
    }
    const char *context = snag_json_bounded_string(json_object_get(origin, "context_sha256"),
        SNAG_SHA256_HEX_LEN);
    out->startup = origin;
    return snag_json_exact_keys(origin, "seq end sha256 context_sha256") && context &&
        snag_hex_is_lower(context, SNAG_SHA256_HEX_LEN);
}

static bool
recovery_same_string(const json_t *object, const char *key, const char *expected)
{
    const json_t *value = json_object_get(object, key);
    const char *text = json_string_value(value);
    return text && json_string_length(value) == strlen(expected) && !strcmp(text, expected);
}

static bool
recovery_anchor_at(const struct snag_binary_anchor *anchor, const json_t *cut)
{
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    bytes_hex(digest, anchor->digest, sizeof(anchor->digest));
    return recovery_cut_matches(cut, anchor->next_seq - 1u, (int64_t)anchor->end, digest);
}

static int
recovery_lead_origin(struct recovery_origin *origin, const struct snag_binary_record *record,
    uint64_t sequence, const struct snag_binary_anchor *before, uint32_t count)
{
    uint16_t previous = origin->previous_kind;
    origin->previous_kind = record->kind;
    if (!origin->first_input && (record->kind == SNAG_BINARY_INPUT_RECEIVED ||
        record->kind == SNAG_BINARY_IRC_ADMITTED || record->kind == SNAG_BINARY_TURN_STARTED ||
        record->kind == SNAG_BINARY_INPUT_TIMER_RECEIVED)) {
        if (record->kind != SNAG_BINARY_INPUT_RECEIVED || sequence != origin->initial_seq)
            return snag_errno(ESTALE);
        origin->first_input = true;
    }
    if (!origin->first_input || origin->matched || record->kind != SNAG_BINARY_PUBLIC_PROJECTION ||
        record->flags != SNAG_BINARY_RECORD_OPTIONAL) return 0;
    json_t *receipt = json_loadb((const char *)record->payload, record->size,
        JSON_REJECT_DUPLICATES, NULL);
    const json_t *input = json_object_get(receipt, "input");
    uint64_t input_seq;
    bool for_origin = snag_json_integer_u64(input, "seq", &input_seq) == 0 &&
        input_seq == origin->initial_seq;
    if (for_origin) {
        bool v4 = record->version == SNAG_BINARY_TURN_PROJECTION_VERSION;
        bool initial = record->version == SNAG_BINARY_INITIAL_PROJECTION_VERSION;
        const json_t *terminal = json_object_get(receipt, v4 ? "close" : "terminal");
        origin->matched = count == 1u &&
            ((v4 && previous == SNAG_BINARY_TURN_COMPLETED) ||
                (initial && previous == SNAG_BINARY_RESPONSE_COMPLETED)) &&
            recovery_anchor_at(before, terminal) &&
            recovery_same_string(input, "request", origin->request) &&
            recovery_same_string(input, "source", "submit") &&
            recovery_same_string(receipt, "session", origin->session) &&
            recovery_same_string(receipt, "instance", origin->predecessor);
    }
    json_decref(receipt);
    return for_origin && !origin->matched ? snag_errno(ESTALE) : 0;
}

static int
recovery_index_bytes(int index, uint64_t count, const struct snag_buf *expected)
{
    int64_t offset;
    if (snag_binary_index_end(count, &offset) < 0) return -1;
    unsigned char bytes[4096];
    for (size_t read = 0u; read < expected->len;) {
        size_t remaining = expected->len - read;
        size_t take = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
        ssize_t got = snag_pread(index, bytes, take, offset + (int64_t)read);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 ||
            memcmp(bytes, (const unsigned char *)expected->data + read, (size_t)got))
            return snag_errno(ESTALE);
        read += (size_t)got;
    }
    return 0;
}

static int
recovery_index_extent(int directory, int index, uint64_t count)
{
    int64_t expected;
    snag_file_info opened, named;
    if (snag_binary_index_end(count, &expected) < 0 || snag_fstat(index, &opened) < 0 ||
        snag_lstat_at(directory, "history.idx", &named) < 0 ||
        !snag_file_unchanged(&opened, &named) || opened.st_nlink != 1u ||
        opened.st_size != expected) return snag_errno(ESTALE);
    return 0;
}

static int
recovery_index_through(int fd, int index, const json_t *cut, struct recovery_origin *origin,
    struct snag_binary_identity *identity, struct snag_binary_anchor *anchor,
    struct snag_binary_index_tree *tree)
{
    uint64_t end;
    if (snag_json_integer_u64(cut, "end", &end) < 0 ||
        read_identity(fd, end, identity, anchor) < 0) return -1;
    if (snag_binary_index_header_read(index, identity) != 0) return snag_errno(ESTALE);
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf index_bytes = {.max = SNAG_BINARY_INDEX_TREE_BATCH_MAX};
    int rc = -1;
    while (anchor->end < end) {
        struct snag_binary_batch batch;
        struct snag_binary_anchor after;
        snag_buf_reset(&index_bytes);
        if (snag_binary_batch_read(fd, end, anchor, &scratch, &batch, &after) != 0 ||
            snag_binary_index_tree_append_batch(&index_bytes, tree, identity, anchor, &after,
                batch.data, batch.size) < 0 ||
            recovery_index_bytes(index, anchor->next_seq - 1u, &index_bytes) < 0) goto done;
        if (origin && origin->startup && anchor->next_seq == 1u) {
            if (after.next_seq != 2u || !recovery_anchor_at(&after, origin->startup)) {
                snag_errno(ESTALE);
                goto done;
            }
            origin->matched = true;
        }
        if (origin && !origin->startup && !origin->matched) {
            size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
            for (uint32_t i = 0u; i < batch.count; ++i) {
                struct snag_binary_record record;
                uint64_t sequence;
                if (snag_binary_record_next(&batch, &offset, &record, &sequence) != 0 ||
                    recovery_lead_origin(origin, &record, sequence, anchor, batch.count) < 0)
                    goto done;
            }
        }
        *anchor = after;
    }
    if ((origin && !origin->matched) || !recovery_anchor_at(anchor, cut)) {
        snag_errno(ESTALE);
        goto done;
    }
    rc = 0;
done:
    snag_buf_free(&scratch);
    snag_buf_free(&index_bytes);
    return rc;
}

static int
recovery_readback(int fd, int index, uint64_t end, const struct snag_binary_anchor *before,
    const struct snag_buf *payload, struct snag_binary_anchor *boundary,
    const struct snag_binary_identity *identity, struct snag_binary_index_tree *tree)
{
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf index_bytes = {.max = SNAG_BINARY_INDEX_TREE_BATCH_MAX};
    struct snag_binary_batch batch;
    struct snag_binary_anchor after;
    struct snag_binary_record record;
    size_t cursor = SNAG_BINARY_BATCH_HEADER_SIZE;
    uint64_t sequence;
    int rc = -1;
    if (snag_binary_batch_read(fd, end, before, &scratch, &batch, &after) != 0 ||
        after.end != end || after.turns != before->turns || batch.count != 1u ||
        snag_binary_record_next(&batch, &cursor, &record, &sequence) != 0 ||
        sequence != before->next_seq || record.kind != SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY ||
        record.version != 1u || record.flags || record.active_time ||
        record.size != payload->len || memcmp(record.payload, payload->data, payload->len)) {
        snag_errno(ESTALE);
    } else if (!snag_binary_index_tree_append_batch(&index_bytes, tree, identity,
            before, &after, batch.data, batch.size) &&
        !recovery_index_bytes(index, before->next_seq - 1u, &index_bytes)) {
        *boundary = after;
        rc = 0;
    }
    snag_buf_free(&scratch);
    snag_buf_free(&index_bytes);
    return rc;
}

static int
recovery_write(struct snag_session *source, int index,
    const struct snag_binary_identity *identity,
    const struct snag_binary_anchor *before, const struct snag_binary_index_tree *tree,
    const struct snag_buf *payload, uint64_t *end)
{
    struct snag_binary_io *io = NULL;
    int rc = -1;
    if (recovery_index_extent(source->dir_fd, index, tree->count) < 0 ||
        !(io = snag_binary_io_start(source->log_fd, before, NULL)) ||
        snag_binary_io_index_setup(io, index, identity, tree) < 0) goto done;
    struct snag_binary_record record = {.kind = SNAG_BINARY_CONTEXT_RECOVERY_BOUNDARY,
        .version = 1u, .timestamp_ms = snag_time_ms(), .payload = payload->data,
        .size = payload->len};
    if (snag_binary_io_submit(io, &record, 1u, before->turns) < 0) goto done;
    struct snag_binary_io_result result = {0};
    do {
        rc = snag_binary_io_take(io, &result);
        if (rc == 1) (void)snag_wakeup_wait(snag_binary_io_wake(io), -1);
    } while (rc == 1);
    if (!rc && result.index_error) rc = snag_errno(result.index_error);
    if (!rc) *end = result.durable.end;
done: {
    int saved = errno;
    (void)snag_binary_io_close(io);
    errno = saved;
    return rc;
}
}

static int
sync_recovery_file(int fd)
{
#ifdef _WIN32
    return snag_sync_file(fd);
#else
    /* Ordinary owner acknowledgements use asynchronous writeback. The held
     * boundary must survive a lost reply and owner replacement. */
    int rc;
    do {
        rc = fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
#endif
}

static bool
recovery_at_predecessor(const struct snag_session *state, const struct snag_managed_resume_cut *cut,
    const struct snag_binary_recovery *verified)
{
    return !verified->incomplete_tail_bytes && recovery_idle(state) &&
        state->next_seq == cut->seq + 1u && state->log_end == (int64_t)cut->end &&
        !strcmp(state->prev_sha256, cut->sha256);
}

static void
recovery_adopt_reduction(struct snag_session *owner, struct snag_session *reduced)
{
    reduced->dir_fd = owner->dir_fd;
    reduced->lock_fd = owner->lock_fd;
    reduced->log_fd = owner->log_fd;
    reduced->dir_path = owner->dir_path;
    owner->dir_fd = owner->lock_fd = owner->log_fd = -1;
    owner->dir_path = NULL;
    snag_session_close(owner);
    *owner = *reduced;
    snag_session_init(reduced);
}

int
snag_store_prepare_recovery_owner(struct snag_store *store, struct snag_session *owner,
    const char *id, const struct snag_managed_resume_cut *pins, char *error, size_t error_size)
{
    if (snag_store_open_recovery_files(store, owner, id, pins, error, error_size) < 0)
        return -1;
    struct snag_session reduced;
    struct snag_binary_recovery verified;
    snag_session_init(&reduced);
    int rc = snag_store_reconcile_binary(owner, &reduced, NULL, NULL, &verified, NULL,
        error, error_size);
    if (!rc && !recovery_at_predecessor(&reduced, pins, &verified))
        rc = snag_fail(error, error_size, ESTALE, "recovery owner is not at its idle cut");
    if (!rc) recovery_adopt_reduction(owner, &reduced);
    snag_session_close(&reduced);
    return rc;
}

static int
recovery_adopt_owner(struct snag_session *owner, struct snag_session *reduced,
    const struct snag_binary_identity *identity, const struct snag_binary_anchor *after,
    const struct snag_binary_index_tree *tree, const struct snag_binary_checkpoint_sources *sources,
    bool reopening, char *error, size_t error_size)
{
    reduced->next_seq = after->next_seq;
    reduced->log_end = (int64_t)after->end;
    bytes_hex(reduced->prev_sha256, after->digest, sizeof(after->digest));
    recovery_adopt_reduction(owner, reduced);

    struct snag_binary_producer producer = {0};
    struct snag_binary_checkpoint_index access = {.identity = *identity,
        .boundary = *after, .tree = *tree};
    const uint64_t empty[2] = {0};
    if (reopening && snag_binary_producer_restore(&producer, owner->log_fd, after,
            &access, sources, owner, NULL, NULL) < 0) return -1;
    if (snag_session_bind_binary(owner, identity, after, tree, &producer, sources, NULL,
            error, error_size) < 0 ||
        snag_session_binary_checkpoint_setup(owner, owner->dir_fd, empty, empty, &access,
            error, error_size) < 0) {
        snag_binary_producer_free(&producer);
        return -1;
    }
    int index = snag_open_private_append_at(owner->dir_fd, "history.idx", false);
    if (index < 0) return -1;
    unsigned char root[32];
    struct snag_binary_index_tree cached;
    if (snag_binary_index_tree_root(tree, root) < 0 ||
        snag_binary_index_tree_load(index, identity, tree->count, root, &cached) != 0 ||
        snag_session_binary_index_adopt(owner, index, error, error_size) < 0) {
        (void)close(index);
        return -1;
    }
    return 0;
}

int
snag_store_reopen_released_recovery(struct snag_store *store, struct snag_session *owner,
    const char *id, const struct snag_managed_resume_cut *cut, char *error, size_t error_size)
{
    if (snag_store_open_recovery_files(store, owner, id, cut, error, error_size) < 0)
        return -1;
    if (owner->log_end < 0 || (uint64_t)owner->log_end != cut->end || cut->end > INT64_MAX)
        return snag_fail(error, error_size, ESTALE, "released recovery journal is not at EOF");
    struct snag_session reduced;
    struct snag_binary_recovery verified;
    struct snag_binary_checkpoint_sources sources = {0};
    struct snag_binary_identity identity;
    struct snag_binary_anchor through;
    struct snag_binary_index_tree tree = {0};
    snag_session_init(&reduced);
    int rc = -1;
    int index = snag_open_private_append_at(owner->dir_fd, "history.idx", false);
    json_t *frontier = json_pack("{s:I,s:I,s:s}", "seq", (json_int_t)cut->seq,
        "end", (json_int_t)cut->end, "sha256", cut->sha256);
    if (!frontier || index < 0 ||
        snag_store_reconcile_binary(owner, &reduced, NULL, NULL, &verified, &sources,
            error, error_size) < 0) goto done;
    if (!verified.crossed_recovery_boundary || verified.incomplete_tail_bytes ||
        !reduced.context_recovery_seq || reduced.fork ||
        !recovery_anchor_at(&verified.verified, frontier) ||
        recovery_index_extent(owner->dir_fd, index, cut->seq) < 0 ||
        recovery_index_through(owner->log_fd, index, frontier, NULL, &identity,
            &through, &tree) < 0 ||
        recovery_index_extent(owner->dir_fd, index, cut->seq) < 0 ||
        snag_store_recheck_recovery_files(store, owner, cut) < 0 ||
        recovery_adopt_owner(owner, &reduced, &identity, &through, &tree, &sources, true,
            error, error_size) < 0 ||
        !snag_session_update_cut_eligible(owner) || owner->pending_queue_count) {
        snag_fail(error, error_size, ESTALE, "released recovery is not at a settled native cut");
        goto done;
    }
    rc = 0;
done:
    if (index >= 0) (void)close(index);
    json_decref(frontier);
    snag_session_close(&reduced);
    snag_binary_checkpoint_sources_free(&sources);
    return rc;
}

static int
write_recovery_boundary(struct snag_store *store, struct snag_session *source,
    const struct snag_managed_resume_cut *pins, const json_t *event, const json_t *origin,
    struct snag_journal_cursor *boundary, bool activate, char *error, size_t error_size)
{
    struct snag_buf payload = {.max = SNAG_MAX_EVENT_LINE};
    const json_t *cut = json_object_get(event, "cut");
    struct recovery_origin witness = {0};
    enum snag_binary_kind kind;
    if (!store || !pins || !boundary || pins->end > INT64_MAX ||
        !snag_hex_is_lower(pins->sha256, SNAG_SHA256_HEX_LEN) ||
        !recovery_cut_matches(cut, pins->seq, (int64_t)pins->end, pins->sha256) ||
        snag_binary_legacy_encode(&payload, "context_recovery_boundary", event, &kind) < 0 ||
        !recovery_origin_read(event, origin, &witness) ||
        strcmp(source->id, snag_json_string(event, "session"))) {
        snag_buf_free(&payload);
        return snag_fail(error, error_size, EINVAL, "invalid managed recovery operation");
    }
    struct snag_session reduced;
    snag_session_init(&reduced);
    struct snag_binary_recovery verified;
    struct snag_binary_identity identity;
    struct snag_binary_anchor before, after;
    struct snag_binary_index_tree tree = {0};
    struct snag_binary_checkpoint_sources sources = {0};
    int rc = -1, index = -1;
    if (snag_store_recheck_recovery_files(store, source, pins) < 0 ||
        snag_store_reconcile_binary(source, &reduced, NULL, NULL, &verified,
            activate ? &sources : NULL, error, error_size) < 0) goto done;
    index = snag_open_private_append_at(source->dir_fd, "history.idx", false);
    if (index < 0 || verified.incomplete_tail_bytes ||
        recovery_index_through(source->log_fd, index, cut, &witness, &identity,
            &before, &tree) < 0) {
        snag_fail(error, error_size, ESTALE, "managed recovery cut or original role changed");
        goto done;
    }
    uint64_t end = verified.verified.end;
    if (end == before.end) {
        if (reduce_recovery_boundary(&reduced, event, before.next_seq, error, error_size) < 0)
            goto done;
        if (snag_store_recheck_recovery_files(store, source, pins) < 0 ||
            recovery_write(source, index, &identity, &before, &tree, &payload, &end) < 0) {
            snag_fail(error, error_size, errno, "managed recovery write was not acknowledged");
            goto done;
        }
    } else if (activate || reduced.context_recovery_seq != before.next_seq ||
        verified.verified.next_seq != before.next_seq + 1u) {
        snag_fail(error, error_size, ESTALE, "recovery operation no longer at the held frontier");
        goto done;
    }
    snag_file_info journal;
    if (recovery_readback(source->log_fd, index, end, &before, &payload, &after, &identity,
            &tree) < 0 ||
        recovery_index_extent(source->dir_fd, index, tree.count) < 0 ||
        sync_recovery_file(source->log_fd) < 0 || sync_recovery_file(index) < 0 ||
        recovery_index_extent(source->dir_fd, index, tree.count) < 0 ||
        snag_store_recheck_recovery_files(store, source, pins) < 0 ||
        snag_fstat(source->log_fd, &journal) < 0 || (uint64_t)journal.st_size != end) {
        snag_fail(error, error_size, errno, "cannot verify the exact managed recovery boundary");
        goto done;
    }
    if (activate && recovery_adopt_owner(source, &reduced, &identity, &after, &tree, &sources,
            false, error, error_size) < 0) goto done;
    *boundary = (struct snag_journal_cursor){.offset = (int64_t)after.end,
        .next_seq = after.next_seq};
    bytes_hex(boundary->prev_sha256, after.digest, sizeof(after.digest));
    rc = 0;
done: {
    int saved = errno;
    snag_buf_free(&payload);
    snag_session_close(&reduced);
    if (index >= 0) (void)close(index);
    snag_binary_checkpoint_sources_free(&sources);
    errno = saved;
    return rc;
}
}

int
snag_store_activate_recovery_owner(struct snag_store *store, struct snag_session *owner,
    const struct snag_managed_resume_cut *pins, const json_t *event, const json_t *origin,
    struct snag_journal_cursor *boundary, char *error, size_t error_size)
{
    return write_recovery_boundary(store, owner, pins, event, origin, boundary, true,
        error, error_size);
}

int
snag_store_write_recovery_boundary(struct snag_store *store,
    const struct snag_managed_resume_cut *pins, const json_t *event, const json_t *origin,
    struct snag_journal_cursor *boundary, char *error, size_t error_size)
{
    if (!store) return snag_fail(error, error_size, EINVAL, "invalid managed recovery store");
    struct snag_session source;
    snag_session_init(&source);
    int rc = snag_store_open_recovery_files(store, &source, snag_json_string(event, "session"),
        pins, error, error_size);
    if (!rc)
        rc = write_recovery_boundary(store, &source, pins, event, origin, boundary, false,
            error, error_size);
    int saved = errno;
    snag_session_close(&source);
    errno = saved;
    return rc;
}
