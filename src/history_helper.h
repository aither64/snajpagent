/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_HISTORY_HELPER_H
#define SNAJPAGENT_HISTORY_HELPER_H

#include <stdbool.h>
#include <stdint.h>

struct snag_journal_cursor;
struct snag_protected_turn;
struct snag_session;
struct snag_store;

typedef bool (*snag_protected_scope_fn)(void *, const char *provider, const char *model,
    const char *scope);
/* The caller owns an idle writer at this exact cut and checks its sources.
 * Success transfers only the verified typed producer frontier. */
int snag_history_restore_protected_turns(struct snag_store *, struct snag_session *,
    const struct snag_journal_cursor *, uint64_t initial, const char *request,
    snag_protected_scope_fn, void *, struct snag_protected_turn *);

int snag_history_helper_main(int argc, char **argv);

#endif
