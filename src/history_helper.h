/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_HISTORY_HELPER_H
#define SNAJPAGENT_HISTORY_HELPER_H

#include "json.h"

#include <stdbool.h>
#include <stdint.h>

struct snag_config;
struct snag_journal_cursor;
struct snag_protected_turn;
struct snag_secret_set;
struct snag_session;
struct snag_store;
struct snag_wire_secrets;

typedef bool (*snag_protected_scope_fn)(void *, const char *provider, const char *model,
    const char *effort, const char *scope);
struct snag_history_recovery {
    const json_t *proof;
    const char *instance;
    const struct snag_journal_cursor *startup;
    uint64_t turn_base;
};
/* The caller owns an idle writer at this exact cut and checks its sources.
 * Success transfers only the verified typed producer frontier. */
int snag_history_restore_protected_turns(struct snag_store *, struct snag_session *,
    const struct snag_journal_cursor *, uint64_t initial, const char *request,
    const json_t *startup, struct snag_history_recovery *, bool mixed, bool direct_subscription,
    const struct snag_wire_secrets *chat_masks, const struct snag_secret_set *base_masks,
    struct snag_secret_set *restored_masks, const struct snag_config *fixed_primary,
    snag_protected_scope_fn, void *, struct snag_protected_turn *);
json_t *snag_history_startup(uint64_t end, const char *sha256, const char *context_sha256);

int snag_history_helper_main(int argc, char **argv);

#endif
