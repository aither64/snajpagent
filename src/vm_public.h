/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_VM_PUBLIC_H
#define SNAJPAGENT_VM_PUBLIC_H

#include "json.h"
#include "wire.h"

/* Project chronological public history events into response text blocks.
 * Identity is response ID plus public-item ordinal: final graph local IDs may
 * differ from streaming local IDs, and tool calls do not consume ordinals.
 * Final/terminal snapshots replace streamed text, preserving block identity.
 * Native reader annotations provide canonical snapshots and prior stream ends
 * so a loaded page emits only its own part of the completed body.
 * Input comes from the public history reader. Source byte metadata preserves
 * offsets through redaction; joined chunks receive a second redaction pass. */
json_t *snag_vm_public_blocks(
    const json_t *events, const struct snag_wire_secrets *, char *, size_t);
/* Terminal response state, or NULL for other event types. */
const char *snag_vm_public_state(const char *type);
/* Add source byte counts before the reader drops its unredacted event data. */
int snag_vm_public_source_bytes(json_t *event, const json_t *source_data);

#define SNAG_VM_PREVIEW_BYTES (16u * 1024u)
#define SNAG_VM_TERMINAL_ROWS 100u

/* Whole terminal public ordinals and logical byte ranges. With a complete
 * literal set also project bounded previews. NULL produces source coordinates only. */
json_t *snag_vm_terminal_rows(const json_t *response, const struct snag_wire_secrets *literals,
    uint64_t deadline);
/* Filter a complete source item, then check the resulting plain preview. */
int snag_vm_terminal_preview(struct snag_buf *, const char *, size_t,
    const struct snag_wire_secrets *, uint64_t deadline);
/* Filter a private caption using the full original's match context. A clip
 * or a literal crossing the end of the caption leaves no safe prefix. */
int snag_vm_private_caption(struct snag_buf *, const char *, size_t, size_t visible,
    const struct snag_wire_secrets *, uint64_t deadline);
/* Reject any loaded literal re-created by formatting or clipping. */
int snag_vm_preview_rescan(const struct snag_buf *, const struct snag_wire_secrets *, uint64_t);
struct snag_vm_preview {
    struct snag_buf text, carry;
    bool clipped;
};

int snag_vm_plain_preview(struct snag_buf *, const char *, size_t, bool *clipped);
/* Input is a complete UTF-8 fragment of an already validated contiguous item. */
int snag_vm_preview_append(struct snag_vm_preview *, const char *, size_t,
    const struct snag_wire_secrets *, uint64_t deadline);
int snag_vm_preview_snapshot(const struct snag_vm_preview *, struct snag_buf *, bool *clipped);
void snag_vm_preview_close(struct snag_vm_preview *);

#endif
