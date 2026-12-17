/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_SESSION_VIEW_H
#define SNAJPAGENT_SESSION_VIEW_H

#include "json.h"
#include "session_relay.h"
#include "term.h"

#include <pthread.h>

/* SV/1 frames carry offset/total (little endian u64), then JSON bytes. The
 * message bound admits the existing 1 MiB prompt even when every byte needs a
 * six-byte JSON escape, plus a frame of routing/receipt metadata. */
#define SNAG_VIEW_MESSAGE_MAX (6u * SNAG_MAX_DIRECT_PROMPT + SNAG_SESSION_FRAME_MAX)
struct snag_view_channel {
    int fd;
    struct snag_view_local *local;
    unsigned int local_side;
    bool verified;
    struct snag_session_packet incoming, outgoing;
    struct snag_buf input, encoded;
    uint64_t total, read_deadline, write_deadline;
    char *output;
    size_t output_len, output_offset;
    json_t *received;
};

void snag_view_channel_init(struct snag_view_channel *, int fd);
void snag_view_channel_close(struct snag_view_channel *);
/* A private pair for one engine and its workspace. Each endpoint has one owning
 * thread; closing either endpoint is reported by the peer's next I/O operation.
 * A single queued frame per direction preserves transport backpressure. */
int snag_view_channel_pair(struct snag_view_channel pair[2]);
bool snag_view_channel_opened(const struct snag_view_channel *);
/* Queue one JSON message; borrows the value. EAGAIN preserves pending output. */
int snag_view_channel_send(struct snag_view_channel *, const json_t *);
/* One transport slice per call. 1 complete, 0 partial/would-block, -1 failure.
 * A blocked private write buffers incoming fragments so simultaneous writes can
 * progress; read transfers the completed JSON object to the caller. */
int snag_view_channel_write(struct snag_view_channel *);
int snag_view_channel_read(struct snag_view_channel *, json_t **);

struct snag_irc_query_target;
/* Query routes retain the exact local identity, connection epoch and recipient.
 * Destination numbers are UI selectors and are resolved only by the owner. */
json_t *snag_view_query_route(const struct snag_irc_query_target *);
int snag_view_query_read(const json_t *, struct snag_irc_query_target *);
struct snag_irc_conversation_target;
int snag_view_conversation_read(const json_t *, struct snag_irc_conversation_target *);
const char *snag_view_conversation_name(const json_t *);

/* Validate a present private annotation against the submitted UTF-8 bytes. */
int snag_view_private_input_digest(const json_t *, const char *text, char *digest);
json_t *snag_view_restore_file_input(const char *text, const char *digest, size_t *visible);

struct snag_view_server;
struct snag_view_callbacks {
    /* All callbacks run on the presentation owner, never on the engine. */
    /* Bound returns -1 on failure, or 1 when terminal drafts lack exact routes. */
    int (*bound)(void *, uint64_t generation);
    /* Generation zero is an independent send, never a controller attachment. */
    int (*submit)(void *, const char *id, const char *text, const json_t *route,
        uint64_t generation, bool terminal, bool queued, int verbosity, bool echoed, bool local,
        const json_t *capture, const json_t *private_input);
    int (*control)(void *, bool quit);
    void *opaque;
    int (*feedback)(void *, const json_t *route, enum snag_term_feedback,
        const char *label, const char *text, const json_t *origin);
    /* Retain acknowledged semantic edits in the ordinary terminal editor. */
    int (*draft)(void *, const json_t *route, const char *text, size_t cursor);
    int (*input_control)(void *, enum snag_term_action, const json_t *capture);
    int (*presented)(void *, uint64_t audio_epoch);
    int (*turn_input)(void *, enum snag_term_action, uint64_t generation, const json_t *request);
    bool submit_direct, prepare_shutdown, snapshot_ready, goal_policy, queue_access;
};

#if SNAJPAGENT_VM
struct snag_view_server *snag_view_server_open(int dir_fd, const char *path, int lock_fd,
    const char *session, struct snag_session_relay *, struct snag_view_callbacks);
/* Takes a private endpoint on success. Loss requests engine shutdown; detach
 * and whole-terminal takeover are unavailable for this workspace-owned engine. */
struct snag_view_server *snag_view_server_direct(struct snag_view_channel *,
    const char *session, struct snag_view_callbacks);
void snag_view_server_close(struct snag_view_server *);
const char *snag_view_server_instance(const struct snag_view_server *);
/* Stop admission before dropping the writer lock; publish exit after it closes. */
void snag_view_server_stop(struct snag_view_server *);
void snag_view_server_exit(struct snag_view_server *, unsigned int status);
bool snag_view_server_busy(const struct snag_view_server *);
/* Nonblocking service. Malformed/stalled peers are isolated from the owner. */
void snag_view_server_step(struct snag_view_server *);
/* Borrow immutable snapshots/receipts. Replaces pending coalescible state;
 * receipts survive a connection loss for the lifetime of this owner. */
void snag_view_server_state(struct snag_view_server *, const json_t *, const json_t *);
/* Borrow the presentation runtime's short one-way revocation fence. It is
 * independent of controller admission; the owner keeps both objects alive. */
void snag_view_server_direct_tail_guard(struct snag_view_server *, pthread_mutex_t *,
    const bool *);
void snag_view_server_direct_tail_access(struct snag_view_server *, bool);
/* Freeze relay permissions before servicing peers. */
void snag_view_server_goal_directory(struct snag_view_server *, bool goal_access,
    const json_t *, const json_t *, uint64_t);
/* Replace the owner-private snapshot independently of coalesced state and access. */
void snag_view_server_goals(struct snag_view_server *, const json_t *, const json_t *, uint64_t);
void snag_view_server_irc_reader(struct snag_view_server *,
    int (*)(void *, uint64_t, const json_t *));
void snag_view_server_irc_contact(struct snag_view_server *);
int snag_view_server_irc_reply(struct snag_view_server *, uint64_t, const json_t *);
int snag_view_server_result(struct snag_view_server *, const char *id,
    const char *status, uint64_t seq, const char *event);
int snag_view_server_control_result(struct snag_view_server *, const json_t *);
/* Atomically seal the bound relay and publish its preallocated prepared
 * receipt. No mutation is accepted after this succeeds; passive peers and
 * receipt lookup remain available until ordinary owner shutdown. */
int snag_view_server_prepare_shutdown(
    struct snag_view_server *, uint64_t generation, const json_t *);
int snag_view_server_read_result(struct snag_view_server *, const json_t *);
int snag_view_server_command_result(struct snag_view_server *, const json_t *);
int snag_view_server_report(struct snag_view_server *, const json_t *, const char *error);
bool snag_view_server_attached(const struct snag_view_server *);
/* Snapshot already synchronized ordinary drafts without taking a controller lease. */
json_t *snag_view_server_drafts(const struct snag_view_server *);
/* Transfer an ordinary terminal draft before binding a semantic controller. */
int snag_view_server_draft(struct snag_view_server *, const json_t *route,
    const struct snag_buf *, size_t cursor);
/* Called only for the bound terminal peer, after its repaint barrier. */
int snag_view_server_terminal(struct snag_view_server *, const unsigned char *reference);
int snag_view_server_terminal_generation(struct snag_view_server *, const char *, uint64_t *);

#else
static inline int
snag_view_server_report(struct snag_view_server *server, const json_t *report, const char *error)
{
    (void)server;
    (void)report;
    (void)error;
    return 0;
}

static inline int
snag_view_server_terminal_generation(struct snag_view_server *server, const char *id,
    uint64_t *generation)
{
    (void)server;
    (void)id;
    *generation = 0u;
    return 0;
}

static inline int
snag_view_server_terminal(struct snag_view_server *server, const unsigned char *reference)
{
    (void)server;
    (void)reference;
    return -1;
}

static inline int
snag_view_server_control_result(struct snag_view_server *server, const json_t *result)
{
    (void)server;
    (void)result;
    return 0;
}

static inline int
snag_view_server_command_result(struct snag_view_server *server, const json_t *result)
{
    (void)server;
    (void)result;
    return 0;
}

static inline void
snag_view_server_stop(struct snag_view_server *server)
{
    (void)server;
}

static inline void
snag_view_server_exit(struct snag_view_server *server, unsigned int status)
{
    (void)server;
    (void)status;
}

static inline bool
snag_view_server_busy(const struct snag_view_server *server)
{
    (void)server;
    return false;
}

static inline void
snag_view_server_close(struct snag_view_server *server)
{
    (void)server;
}

static inline void
snag_view_server_step(struct snag_view_server *server)
{
    (void)server;
}

static inline json_t *
snag_view_server_drafts(const struct snag_view_server *server)
{
    (void)server;
    return NULL;
}

static inline void
snag_view_server_state(struct snag_view_server *server, const json_t *state,
    const json_t *tail)
{
    (void)server;
    (void)state;
    (void)tail;
}

static inline int
snag_view_server_result(struct snag_view_server *server, const char *id,
    const char *status, uint64_t seq, const char *event)
{
    (void)server;
    (void)id;
    (void)status;
    (void)seq;
    (void)event;
    return 0;
}

static inline bool
snag_view_server_attached(const struct snag_view_server *server)
{
    (void)server;
    return false;
}
#endif /* SNAJPAGENT_VM */

#endif
