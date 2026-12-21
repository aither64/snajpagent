/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_PROTECTED_TURN_H
#define SNAJPAGENT_PROTECTED_TURN_H

#include "base.h"
#include "vm_public.h"

struct snag_protected_turn {
    json_t *queue, *steers, *items, *calls, *fragments, *input, *responses;
    json_t *primary, *fallback;
    struct snag_buf irc_sources;
    uint64_t last_irc_input;
    const char *kind, *outcome;
    uint64_t input_seq, start, turn_started, cycle, completed_tool_cycles;
    char turn[SNAG_ID_HEX_LEN + 1u], response[SNAG_ID_HEX_LEN + 1u];
    char final[SNAG_ID_HEX_LEN + 1u];
    char compact[SNAG_ID_HEX_LEN + 1u], summary[SNAG_ID_HEX_LEN + 1u];
    char compact_source[SNAG_SHA256_HEX_LEN + 1u], compact_scope[SNAG_SHA256_HEX_LEN + 1u];
    uint64_t last_close;
    uint64_t fallback_failure;
    size_t final_row; /* One-based position of a completed assistant final answer. */
    bool input_irc, sampled, response_open, cancelled, provider_failed, failure_unsafe;
    bool unsettled_process, unknown_process_outcome;
    bool mixed, direct_subscription, primary_response, fallback_dispatched;
};

void snag_protected_turn_close(struct snag_protected_turn *);
/* Reset after a durable close. A receipt can extend the sealed prefix. A live
 * writer can also advance past a qualified failure with no outcome or receipt.
 * Pending queued inputs retain their original admission sequence. */
void snag_protected_turn_advance(struct snag_protected_turn *);
int snag_protected_turn_event(struct snag_protected_turn *, uint64_t sequence,
    const char *type, const json_t *data);
int snag_protected_turn_fail(struct snag_protected_turn *, uint64_t sequence, const json_t *data);
bool snag_protected_turn_can_withdraw_subscription(const struct snag_protected_turn *);
json_t *snag_protected_turn_user_row(const struct snag_protected_turn *,
    const struct snag_wire_secrets *, uint64_t);
json_t *snag_protected_turn_rows(const struct snag_protected_turn *,
    const struct snag_wire_secrets *, const size_t *private_caption, uint64_t deadline);
bool snag_protected_turn_rows_match(const struct snag_protected_turn *, const json_t *rows,
    bool private_input);

#endif
