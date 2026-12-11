/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_VM_READER_H
#define SNAJPAGENT_VM_READER_H

#include "store.h"
#include "store_binary.h"
#include "vm_document.h"
#include "vm_navigation.h"
#include "vm_search.h"
#include "vm_selection.h"
#include "wake.h"
#include "wire.h"

struct snag_vm_reader;
/* A display position has its own sequence space after the historical prefix.
 * origin == 0 identifies a canonical journal cursor. Otherwise output is an
 * auxiliary presentation boundary and canonical pins its durable dependencies.
 * Display ordinals must never be passed to the model journal APIs. */
struct snag_vm_cursor {
    int64_t offset;
    uint64_t next_seq;
    char prev_sha256[SNAG_SHA256_HEX_LEN + 1u];
    uint64_t origin;
    struct snag_binary_anchor output;
    struct snag_journal_cursor canonical;
};

struct snag_vm_cursor snag_vm_cursor_journal(struct snag_journal_cursor);
struct snag_journal_cursor snag_vm_cursor_canonical(struct snag_vm_cursor);
int snag_vm_cursor_output(struct snag_vm_cursor *, const json_t *);
enum snag_vm_read_kind { SNAG_VM_READ_HISTORY, SNAG_VM_READ_SESSIONS,
    SNAG_VM_READ_REPORT, SNAG_VM_READ_REPORTS };

struct snag_vm_read_request {
    enum snag_vm_read_kind kind;
    uint64_t stored_limit;
    bool catalog_preview;
    json_t *report, *known_reports, *inline_reports;
    /* A query route selects its stable conversation and local identity across
     * all retained generations. Sending still uses the exact captured route. */
    json_t *route;
    /* Immutable full IDs of other open buffers whose verified descriptors stay
     * cached. Request copies the array. Omit to retain only this request's view. */
    json_t *retained_sessions;
    /* Required if this process holds a writer: never probe/close its lock.
     * The caller preserves ownership through this request's completion. */
    char owned_session_id[SNAG_ID_HEX_LEN + 1u];
    char session_id[SNAG_ID_HEX_LEN + 1u];
    bool trusted_tail, pin_tail, refresh, reverse;
    bool project, if_changed, tail_only;
    /* A saved canonical anchor keeps journal coordinates until FOLLOW resumes. */
    bool canonical;
    bool blocks_only, plain, no_color;
    /* Fixed helper budget for an exact, passive canonical page. */
    bool bounded_history;
    unsigned int verbosity, columns;
    /* A projected viewport continues across byte pages until rows fit or its
     * source boundary is reached. Zero preserves single-page scan semantics. */
    unsigned int rows;
    /* A nonempty query scans the complete pinned history/report on the worker. */
    const char *query;
    bool ignorecase, search_reverse;
    struct snag_vm_anchor search_start;
    struct snag_vm_selection selection;
    struct snag_vm_navigation_request navigation;
    /* tail is the owner's bound when trusted; previous is the already
     * displayed bound, independently used by if_changed and tail_only. */
    struct snag_vm_cursor tail, previous, cursor;
    uint64_t before_seq;
    /* Inclusive source event for an anchored viewport, followed by enough
     * later output to fill the requested rows. The reader resolves its cursor. */
    uint64_t start_seq;
};

struct snag_vm_read_result {
    uint64_t generation;
    struct snag_vm_read_request request;
    struct snag_vm_cursor tail, cursor;
    /* Exact exclusive end of a reverse page, including an interior anchor. */
    struct snag_vm_cursor end;
    /* In scan order; entries have seq, type, data and original public-text byte
     * counts for offsets through redaction. Checkpoints are metadata.
     * Private provider payloads and the reader's secret snapshot are filtered. */
    json_t *events;
    json_t *catalog;
    /* Projected history owns chronological display blocks instead of events.
     * Raw encoded output and provider payloads remain private to the worker. */
    json_t *blocks;
    struct snag_vm_document *document;
    struct snag_vm_anchor match;
    struct snag_vm_register copied;
    bool found, wrapped;
    bool best_effort, incomplete, more, unchanged;
    int error_number;
    char error[256];
};

/* Store remains open and immutable until close. Secrets are copied; rebuilding
 * the reader installs a new configuration/redaction snapshot. One background
 * worker owns read-only journal descriptors and performs catalogue/status reads.
 * The request identifies any writer already owned by the calling process. */
struct snag_vm_reader *snag_vm_reader_open(struct snag_store *,
    const struct snag_wire_secrets *, char *, size_t);
void snag_vm_reader_close(struct snag_vm_reader *);
/* New visible work cancels the previous request and discards obsolete results.
 * The returned generation identifies the exact viewport request. */
uint64_t snag_vm_reader_request(struct snag_vm_reader *, const struct snag_vm_read_request *);
void snag_vm_reader_cancel(struct snag_vm_reader *);
/* Consumes a successful incomplete preview after the caller publishes its rows.
 * Reuses the result allocation for source verification. */
uint64_t snag_vm_reader_verify_catalog(struct snag_vm_reader *, struct snag_vm_read_result *);
snag_wake_fd snag_vm_reader_fd(const struct snag_vm_reader *);
/* Nonblocking; ownership transfers to the caller. NULL means no completed work. */
struct snag_vm_read_result *snag_vm_reader_take(struct snag_vm_reader *);
bool snag_vm_reader_progress(struct snag_vm_reader *, uint64_t generation,
    uint64_t *bytes, uint64_t *events, uint64_t *total);
void snag_vm_read_result_free(struct snag_vm_read_result *);

#endif
