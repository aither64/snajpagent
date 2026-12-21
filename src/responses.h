/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_RESPONSES_H
#define SNAJPAGENT_RESPONSES_H

#include "sse.h"
#include "turn.h"

#include <stdbool.h>
#include <stddef.h>

enum snag_failure_kind {
    SNAG_FAILURE_OTHER,
    SNAG_FAILURE_POLICY,
    SNAG_FAILURE_CONTEXT,
    SNAG_FAILURE_OVERLIMIT,
    SNAG_FAILURE_OVERLOADED,
    SNAG_FAILURE_TRANSIENT,
    SNAG_FAILURE_ACCESS
};

struct snag_provider_failure {
    /* HTTP rejection when supplied by the transport; zero is unavailable. */
    long http_status;
    char code[64];
    char type[64];
    char message[256];
    unsigned char private_decision_key[32];
    bool private_decision_key_present;
    /* Positive provider facts; zero means absent, never a measured zero. */
    uint64_t context_limit_tokens;
    uint64_t requested_input_tokens;
    enum snag_output_correction output_correction;
    char clarification_skipped[128];
    bool explicit_availability; /* Structured provider reason, independent of HTTP status. */
    enum snag_failure_kind rejection_kind; /* Agreed temporary class of the structured facts. */
    bool complete_rejection; /* Complete, unambiguous temporary rejection with no output. */
    bool new_input;
    /* The final attempt was safe to repeat, but used up the short transport budget. */
    bool transport_retries_exhausted;
    bool retry_unsafe;
    uint32_t retry_after_ms;
};

struct snag_provider_failure_classification {
    enum snag_failure_kind kind;
    const char *refusal;
    bool transport_retry;
};

const char *snag_provider_refusal(const char *name);
enum snag_failure_kind snag_provider_temporary_failure_kind(const char *name);

/* Text fragments are borrowed for the call. A NULL text with zero length closes
 * the message after its first validated completion snapshot; it adds no text. */
typedef int (*snag_responses_emit_fn)(void *opaque, size_t output_index, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *provider_item_id, const char *text, size_t len);
/* Provider-executed hosted tool activity: bounded, display-only evidence,
 * never a local function call. `started` carries the item identity and the
 * search action when the provider has already supplied it; `finished` carries
 * the terminal status and any retained result sources. Borrowed for the call. */
typedef int (*snag_responses_hosted_fn)(void *opaque, bool started, const char *item_id,
    const char *status, const json_t *action, const json_t *sources);

enum snag_wire_item_kind {
    SNAG_WIRE_ITEM_NONE,
    SNAG_WIRE_ITEM_MESSAGE,
    SNAG_WIRE_ITEM_FUNCTION_CALL,
    SNAG_WIRE_ITEM_INERT
};

enum snag_wire_part_kind {
    SNAG_WIRE_PART_NONE,
    SNAG_WIRE_PART_TEXT,
    SNAG_WIRE_PART_REFUSAL,
    SNAG_WIRE_PART_INERT
};

struct snag_wire_part {
    struct snag_wire_part *next;
    enum snag_wire_part_kind kind;
    struct snag_buf text;
    bool value_seen;
    bool complete;
};

struct snag_wire_item {
    enum snag_wire_item_kind kind;
    size_t output_index;
    size_t terminal_order;
    bool output_index_known;
    bool reasoning_seen;
    json_t *reasoning;
    bool compaction_seen;
    json_t *compaction;
    char *id;
    char *phase;
    char *name;
    char *call_id;
    struct snag_buf arguments;
    struct snag_wire_part *parts;
    size_t part_count;
    bool arguments_seen;
    bool arguments_complete;
    bool complete;
    /* Hosted web-search evidence, bounded and display-only. */
    bool hosted_search;
    bool hosted_started;
    bool hosted_finished;
    char hosted_status[65];
    json_t *hosted_action;
    json_t *hosted_sources;
};

enum snag_responses_preview_stage {
    SNAG_PREVIEW_OFF,
    SNAG_PREVIEW_AWAIT_CREATED,
    SNAG_PREVIEW_AWAIT_MESSAGE,
    SNAG_PREVIEW_AWAIT_PART,
    SNAG_PREVIEW_DELTAS,
    SNAG_PREVIEW_STOPPED
};

struct snag_responses_stream {
    struct snag_wire_item *items;
    size_t item_count, item_capacity;
    size_t aggregate_bytes;
    size_t text_bytes;
    char *response_id;
    struct snag_response_usage usage;
    char service_tier[SNAG_SERVICE_TIER_MAX + 1u];
    snag_responses_emit_fn emit;
    void *opaque;
    snag_responses_hosted_fn hosted;
    void *hosted_opaque;
    /* Compact windows contain retained input messages, not rendered replies. */
    bool compact_context;
    bool created;
    bool terminal;
    bool failed;
    bool retry_unsafe;
    bool observed_auxiliary_output;
    /* Opt-in source evidence, independent of ordinary decoding and emission. */
    enum snag_responses_preview_stage preview_stage;
    size_t preview_end;
    json_int_t preview_sequence; /* -1 when the stream omits sequence_number. */
    char clarification_skipped[128];
    enum snag_output_correction output_correction;
    struct snag_provider_failure provider_failure;
    char error[256];
    char diagnostic[512];
};

void snag_responses_stream_init(
    struct snag_responses_stream *stream, snag_responses_emit_fn emit, void *opaque);
void snag_responses_stream_set_hosted(
    struct snag_responses_stream *stream, snag_responses_hosted_fn hosted, void *opaque);
void snag_responses_stream_free(struct snag_responses_stream *stream);
int snag_responses_sse_record(void *opaque, const struct snag_sse_record *record);
int snag_responses_stream_finish(struct snag_responses_stream *stream,
    struct snag_response_graph *graph, char *error, size_t error_size);
const char *snag_responses_stream_error(const struct snag_responses_stream *stream);
struct snag_provider_failure_classification
snag_provider_failure_classify(const struct snag_provider_failure *failure);
int snag_provider_failure_from_json(const json_t *root, struct snag_provider_failure *failure);

#endif
