/* SPDX-License-Identifier: GPL-2.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "irc_internal.h"
#include "fs.h"
#include "json.h"
#include "net.h"
#include "wake.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __linux__
#include <endian.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#define IRC_MAILBOX 64u
#define IRC_RECORDS (IRC_MAILBOX * (SNAG_CONFIG_IRC_CLIENT_MAX + 1u))

enum irc_record_kind { IRC_EVENT, IRC_TRACE, IRC_VIEW };
struct irc_request {
    enum snag_irc_event_kind kind;
    bool model;
    uint64_t revision;
    const char *text;
    const struct snag_irc_event *event;
    struct snag_irc_query_target *query_open;
    const struct snag_irc_query_target *query_send;
    struct snag_irc_channel_target *channel_open;
    const struct snag_irc_channel_target *channel_target;
    enum snag_irc_channel_action channel_action;
    const struct snag_irc_query_target *connection_target;
    enum snag_irc_connection_action connection_action;
    bool channel_join;
    bool channel_send;
    struct snag_buf *report;
    bool action;
    bool retire;
    struct snag_irc_streams *peer_streams;
    uint64_t peer_transfer;
    bool contact_probe;
    size_t joined_pairs;
    int result, saved_errno;
    char error[256u];
    bool done;
    uint64_t through;
};

struct irc_record {
    enum irc_record_kind kind;
    struct irc_owner *source;
    struct snag_irc_view view;
    struct snag_irc_event event;
    json_t *names;
    unsigned int level;
    char direction;
    char trace[SNAG_IRC_LINE_MAX];
};

struct irc_owner {
    struct snag_irc *runtime;
    struct snag_irc_core *core; /* Only this owner accesses it after startup. */
    struct snag_irc_view sent;  /* Owner-private last published view. */
    struct snag_irc_view view;  /* Engine-private admitted view. */
    json_t *names;              /* Engine-owned; records transfer exclusive snapshots. */
    bool sent_names;
    char endpoint[SNAG_CONFIG_IRC_ENDPOINT_MAX + 1u];
    struct snag_irc_config settings; /* Immutable creation preferences. */
    char routing_room[SNAG_CONFIG_IRC_ROOM_MAX + 2u];
    struct snag_irc_target target;
    pthread_t thread;
    snag_wake_fd wake[2];
    struct irc_request *request; /* Protected by the mailbox mutex. */
    size_t queued;
    size_t new_history;
    uint64_t contact_sequence;
    bool started, stopping, finished;
    bool hosting, contact;
    atomic_bool streams_retired;
    struct snag_irc_event ack; /* Mailbox-protected latest durable position. */
};

struct snag_irc {
    struct irc_owner *owners[SNAG_CONFIG_IRC_CLIENT_MAX + 1u];
    size_t owner_count;
    uint32_t last_destination_id;
    struct snag_irc_core *history; /* Engine-owned replay/admitted history. */
    snag_irc_event_fn event_fn;
    snag_irc_trace_fn trace_fn;
    void *opaque;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    struct irc_record *records[IRC_RECORDS];
    size_t head, count;
    uint64_t published, admitted;
    uint64_t routing_revision;
    uint64_t destinations_generation;
    snag_wake_fd wake[2];
    bool stopping;
    bool identity_changed; /* Mailbox-locked; retained across command drains. */
    bool conversations_bound;
    bool streams_only;
    int failure;
};

static void
record_free(struct irc_record *record)
{
    json_decref(record->names);
    free(record);
}

static int
publish(struct irc_owner *owner, struct irc_record *record, uint64_t *through)
{
    struct snag_irc *irc = owner->runtime;
    int rc = 0;

    record->source = owner;
    pthread_mutex_lock(&irc->mutex);
    while (owner->queued == IRC_MAILBOX && !irc->stopping && !irc->failure)
        pthread_cond_wait(&irc->changed, &irc->mutex);
    if (irc->stopping || irc->failure) {
        record_free(record);
        rc = -1;
    } else {
        ++owner->queued;
        ++irc->published;
        if (through) *through = irc->published;
        irc->records[(irc->head + irc->count++) % IRC_RECORDS] = record;
        snag_wakeup_send(irc->wake[1]);
    }
    pthread_mutex_unlock(&irc->mutex);
    return rc;
}

static int
capture_names(struct irc_owner *owner, struct irc_record *record)
{
    const struct snag_irc_view *old = &owner->sent;
    const struct snag_irc_view *view = &record->view;
    if (!owner->sent_names || old->names_revision != view->names_revision ||
        old->generation != view->generation || strcmp(old->connection, view->connection) ||
        strcmp(old->model, view->model) || strcmp(old->operator, view->operator) ||
        memcmp(old->casemapping, view->casemapping, sizeof(view->casemapping))) {
        record->names = snag_irc_core_names(owner->core);
        if (!record->names) return -1;
        owner->sent_names = true;
    }
    owner->sent = record->view;
    return 0;
}

static int
capture_view(struct irc_owner *owner, struct irc_record *record)
{
    return snag_irc_core_view(owner->core, &record->view) < 0 ? -1 : capture_names(owner, record);
}

static int
receive_event(void *opaque, const struct snag_irc_event *event)
{
    struct irc_owner *owner = opaque;
    struct irc_record *record;

    record = calloc(1u, sizeof(*record));
    if (!record) return -1;
    record->kind = IRC_EVENT;
    record->event = *event;
    if (event->local && !event->routed)
        (void)snag_strcpy(record->event.endpoint, sizeof(record->event.endpoint), owner->endpoint);
    if (capture_view(owner, record) < 0) {
        free(record);
        return -1;
    }
    uint64_t through = 0u;
    if (publish(owner, record, &through) < 0) return -1;
    if (event->routed &&
        (event->route.kind == SNAG_IRC_QUERY || event->route.direction == SNAG_IRC_OUTGOING)) {
        /* A hosted participant's echo must follow durable admission. Private
         * records use this same mailbox order without channel stream acks. */
        struct snag_irc *irc = owner->runtime;
        pthread_mutex_lock(&irc->mutex);
        while (irc->admitted < through && !irc->failure && !irc->stopping && !owner->stopping)
            pthread_cond_wait(&irc->changed, &irc->mutex);
        bool failed = irc->failure || irc->stopping || owner->stopping;
        pthread_mutex_unlock(&irc->mutex);
        if (failed) return -1;
    }
    return 0;
}

static int
receive_trace(void *opaque, unsigned int level, char direction, const char *endpoint,
    const char *text, size_t len)
{
    struct irc_owner *owner = opaque;
    struct irc_record *record = calloc(1u, sizeof(*record));

    if (!record) return -1;
    record->kind = IRC_TRACE;
    record->level = level;
    record->direction = direction;
    if (len >= sizeof(record->trace) ||
        !snag_strcpy(record->event.endpoint, sizeof(record->event.endpoint), endpoint)) {
        free(record);
        return snag_errno(EOVERFLOW);
    }
    memcpy(record->trace, text, len);
    return publish(owner, record, NULL);
}

static int
refresh_view(struct irc_owner *owner)
{
    struct irc_record *record = calloc(1u, sizeof(*record));

    if (!record) return -1;
    if (snag_irc_core_view(owner->core, &record->view) < 0) {
        free(record);
        return -1;
    }
    if (owner->sent_names && memcmp(&owner->sent, &record->view, sizeof(record->view)) == 0) {
        free(record);
        return 0;
    }
    if (capture_names(owner, record) < 0) {
        record_free(record);
        return -1;
    }
    record->kind = IRC_VIEW;
    return publish(owner, record, NULL);
}

static int
execute(struct irc_owner *owner, struct irc_request *request)
{
    struct snag_irc_core *core = owner->core;
    char *error = request->error;
    size_t size = sizeof(request->error);

    if (request->revision && request->revision != owner->sent.revision)
        return snag_fail(error, size, ESTALE, "destination room changed; not performed");
    if (request->event) return snag_irc_core_restore_event(core, request->event);
    if (request->retire) return snag_irc_core_retire(core);
    if (request->peer_streams)
        return snag_irc_core_add_peer_pair(core, request->peer_transfer, request->peer_streams);
    if (request->peer_transfer)
        return snag_irc_core_release_peer_pair(core, request->peer_transfer);
    if (request->contact_probe) return snag_irc_core_contact_ready(core);
    if (request->joined_pairs) return snag_irc_core_streams_joined(core, request->joined_pairs);
    if (request->connection_target)
        return snag_irc_core_connection_action(core, request->connection_target,
            request->connection_action, request->text, request->report, error, size);
    if (request->channel_open)
        return snag_irc_core_channel_open(core, request->query_send, request->text,
            request->channel_join, request->channel_open, error, size);
    if (request->channel_send)
        return snag_irc_core_channel_send(core, request->channel_target, request->kind,
            request->text, request->action, request->report, error, size);
    if (request->channel_target)
        return snag_irc_core_channel_action(core, request->channel_target, request->channel_action,
            request->text, request->report, error, size);
    if (request->query_open && request->query_send)
        return snag_irc_core_query_open_frozen(
            core, request->query_send, request->text, request->query_open, error, size);
    if (request->query_open)
        return snag_irc_core_query_open(core, request->model ? SNAG_IRC_AGENT : SNAG_IRC_OPERATOR,
            request->text, request->query_open, error, size);
    if (request->query_send)
        return snag_irc_core_query_send(core, request->query_send, request->kind, request->text,
            request->action, request->report, error, size);
    return snag_irc_core_send(core, request->model, request->kind, request->text, error, size);
}

static void *
run_owner(void *opaque)
{
    struct irc_owner *owner = opaque;
    struct snag_irc *irc = owner->runtime;
    char error[256u];

    for (;;) {
        struct irc_request *request;
        bool stopping;
        struct snag_irc_event ack;
        int rc;

        snag_wakeup_drain(owner->wake[0]);
        pthread_mutex_lock(&irc->mutex);
        stopping = owner->stopping || irc->stopping || irc->failure;
        ack = owner->ack;
        memset(&owner->ack, 0, sizeof(owner->ack));
        request = owner->request;
        owner->request = NULL;
        pthread_mutex_unlock(&irc->mutex);
        if (stopping) break;
        bool retired = snag_irc_core_stop_if_control_ready(owner->core);
        if (!retired && ack.stream[0] && snag_irc_core_ack(owner->core, &ack) < 0) {
            pthread_mutex_lock(&irc->mutex);
            irc->failure = errno ? errno : EIO;
            pthread_mutex_unlock(&irc->mutex);
            break;
        }
        if (request) {
            bool custody = request->retire || request->peer_transfer || request->joined_pairs ||
                request->contact_probe;
            request->result = !custody && (retired || snag_irc_core_control_pending(owner->core)) ?
                snag_errno(ESTALE) : execute(owner, request);
            request->saved_errno = errno;
            rc = refresh_view(owner);
            pthread_mutex_lock(&irc->mutex);
            if (request->retire) owner->stopping = true;
            request->done = true;
            request->through = irc->published;
            snag_wakeup_send(irc->wake[1]);
            pthread_mutex_unlock(&irc->mutex);
        } else {
            rc = snag_irc_core_tick(owner->core, -1, owner->wake[0], error, sizeof(error));
            if (rc == 0) rc = refresh_view(owner);
        }
        if (rc < 0) {
            pthread_mutex_lock(&irc->mutex);
            if (!irc->failure) irc->failure = errno ? errno : EIO;
            pthread_cond_broadcast(&irc->changed);
            snag_wakeup_send(irc->wake[1]);
            pthread_mutex_unlock(&irc->mutex);
            break;
        }
    }
    pthread_mutex_lock(&irc->mutex);
    owner->finished = true;
    snag_wakeup_send(irc->wake[1]);
    pthread_mutex_unlock(&irc->mutex);
    return NULL;
}

static int
start_owners(struct snag_irc *irc)
{
    pthread_mutex_lock(&irc->mutex);
    errno = irc->failure ? irc->failure : irc->stopping ? ECANCELED : 0;
    pthread_mutex_unlock(&irc->mutex);
    if (errno) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        int rc;

        if (owner->started) continue;
        rc = pthread_create(&owner->thread, NULL, run_owner, owner);
        if (rc) {
            errno = rc;
            return -1;
        }
        owner->started = true;
    }
    return 0;
}

static void
stop_owners(struct snag_irc *irc)
{
    pthread_mutex_lock(&irc->mutex);
    irc->stopping = true;
    pthread_cond_broadcast(&irc->changed);
    for (size_t i = 0u; i < irc->owner_count; ++i)
        if (irc->owners[i]->started) snag_wakeup_send(irc->owners[i]->wake[1]);
    pthread_mutex_unlock(&irc->mutex);
    for (size_t i = 0u; i < irc->owner_count; ++i)
        if (irc->owners[i]->started) {
            pthread_join(irc->owners[i]->thread, NULL);
            irc->owners[i]->started = false;
        }
}

static int
drain(struct snag_irc *irc, int timeout_ms)
{
    size_t remaining;
    int rc;

    do {
        rc = snag_wakeup_wait(irc->wake[0], timeout_ms);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) return -1;
    snag_wakeup_drain(irc->wake[0]);
    pthread_mutex_lock(&irc->mutex);
    remaining = irc->count < IRC_MAILBOX ? irc->count : IRC_MAILBOX;
    while (remaining--) {
        struct irc_record *record = irc->records[irc->head];
        struct irc_owner *owner = record->source;
        int rc = 0;

        irc->head = (irc->head + 1u) % IRC_RECORDS;
        --irc->count;
        --owner->queued;
        pthread_cond_broadcast(&irc->changed);
        if (record->kind != IRC_TRACE) {
            if (strcmp(owner->view.model, record->view.model) != 0 ||
                strcmp(owner->view.operator, record->view.operator) != 0)
                irc->identity_changed = true;
            if (record->view.room[0]) {
                if (owner->routing_room[0] && strcmp(owner->routing_room, record->view.room) != 0) {
                    ++irc->routing_revision;
                }
                memcpy(owner->routing_room, record->view.room, sizeof(owner->routing_room));
            }
            owner->view = record->view;
            if (record->names) {
                json_decref(owner->names);
                owner->names = record->names;
                record->names = NULL;
            }
            owner->target.revision = record->view.revision;
            ++irc->destinations_generation;
        }
        pthread_mutex_unlock(&irc->mutex);
        if (record->kind == IRC_EVENT) {
            if (record->event.kind == SNAG_IRC_HISTORY_READY) {
                if (!owner->new_history && strncmp(record->event.text, "history gap", 11u))
                    record->event.text[0] = '\0';
                owner->new_history = 0u;
            }
            bool duplicate = owner->contact ?
                record->event.stream[0] && record->event.sequence <= owner->contact_sequence :
                snag_irc_core_received(irc->history, &record->event);
            if (!duplicate) {
                if (irc->event_fn) rc = irc->event_fn(irc->opaque, &record->event);
                if (rc == 0) {
                    if (record->event.historical) ++owner->new_history;
                    if (owner->contact) {
                        if (record->event.stream[0])
                            owner->contact_sequence = record->event.sequence;
                    } else {
                        snag_irc_core_remember(irc->history, &record->event);
                        rc = snag_irc_core_accept(irc->history, &record->event);
                    }
                }
            }
            if (rc == 0 && record->event.stream[0]) {
                pthread_mutex_lock(&irc->mutex);
                owner->ack = record->event;
                snag_wakeup_send(owner->wake[1]);
                pthread_mutex_unlock(&irc->mutex);
            }
        } else if (record->kind == IRC_TRACE && irc->trace_fn) {
            rc = irc->trace_fn(irc->opaque, record->level, record->direction,
                record->event.endpoint, record->trace, strlen(record->trace));
        }
        record_free(record);
        pthread_mutex_lock(&irc->mutex);
        ++irc->admitted;
        pthread_cond_broadcast(&irc->changed);
        if (rc < 0) {
            irc->failure = errno ? errno : EIO;
            pthread_cond_broadcast(&irc->changed);
            break;
        }
    }
    if (irc->count) snag_wakeup_send(irc->wake[1]);
    errno = irc->failure;
    pthread_mutex_unlock(&irc->mutex);
    return errno ? -1 : 0;
}

static int
request_owner(struct irc_owner *owner, struct irc_request *request)
{
    struct snag_irc *irc = owner->runtime;
    bool done;

    if (!owner->started) return execute(owner, request);
    request->done = false;
    pthread_mutex_lock(&irc->mutex);
    owner->request = request;
    snag_wakeup_send(owner->wake[1]);
    pthread_mutex_unlock(&irc->mutex);
    do {
        if (drain(irc, 25) < 0) {
            int saved = errno;

            /* The request's stack lifetime ends only after its owner stops. */
            stop_owners(irc);
            errno = saved;
            return -1;
        }
        pthread_mutex_lock(&irc->mutex);
        done = request->done && irc->admitted >= request->through;
        pthread_mutex_unlock(&irc->mutex);
    } while (!done);
    /* Completion cannot overtake the command's emitted records. */
    errno = request->saved_errno;
    return request->result;
}

static void
free_owner(struct irc_owner *owner)
{
    snag_irc_core_close(owner->core);
    json_decref(owner->names);
    snag_wakeup_close(owner->wake);
    free(owner);
}

static struct irc_owner *
host_owner(const struct snag_irc *irc)
{
    return irc->owner_count && irc->owners[0]->hosting ? irc->owners[0] : NULL;
}

static int
add_owner(struct snag_irc *irc, const struct snag_config *config, const char *cwd, bool hosting,
    const char *endpoint, struct snag_irc_streams *streams, uint64_t transfer,
    bool contact, bool empty_history, char *error, size_t error_size)
{
    struct irc_owner *owner;
    struct snag_config local = *config;
    snag_irc_trace_fn trace = irc->trace_fn ? receive_trace : NULL;
    int rc;

    for (size_t i = 0u; i < irc->owner_count; ++i) {
        if (snag_irc_endpoint_equal(irc->owners[i]->endpoint, endpoint) &&
            (!hosting || irc->owners[i]->hosting))
            return 0;
    }
    if ((!contact && hosting && host_owner(irc)) ||
        irc->owner_count == (contact ? SNAG_IRC_DESTINATIONS_MAX :
            SNAG_CONFIG_IRC_CLIENT_MAX + (host_owner(irc) || hosting ? 1u : 0u))) {
        return snag_fail(error, error_size, E2BIG, "IRC role limit reached");
    }
    if (irc->last_destination_id == UINT32_MAX) return snag_errno(EOVERFLOW);
    owner = calloc(1u, sizeof(*owner));
    if (!owner) return -1;

    owner->runtime = irc;
    atomic_init(&owner->streams_retired, false);
    owner->settings = config->irc;
    owner->contact = contact;
    owner->hosting = hosting;
    owner->target = (struct snag_irc_target){++irc->last_destination_id, 1u};
    owner->wake[0] = owner->wake[1] = SNAG_WAKE_INVALID;
    local.irc.listen_explicit = hosting;
    local.irc.client_count = hosting ? 0u : 1u;
    if (contact) {
        /* Opposite ends independently derive the room from the agreed hash. */
        struct snag_irc_contact_labels labels;
        if (!snag_irc_contact_labels(endpoint, &labels)) goto fail;
        (void)snprintf(local.irc.room_name, sizeof(local.irc.room_name),
            SNAG_IRC_CONTACT_ROOM "-%s", labels.hash);
        (void)snag_strcpy(local.irc.model_nick, sizeof(local.irc.model_nick),
            hosting ? SNAG_IRC_CONTACT_HOST : SNAG_IRC_CONTACT_CLIENT);
        (void)snag_strcpy(local.irc.operator_nick, sizeof(local.irc.operator_nick),
            hosting ? SNAG_IRC_CONTACT_OPERATOR_HOST : SNAG_IRC_CONTACT_OPERATOR_CLIENT);
        local.irc.model_nick_implicit = local.irc.operator_nick_implicit = false;
    }
    if (!hosting) local.irc.history_lines = 0u;
    if (!snag_strcpy(owner->endpoint, sizeof(owner->endpoint), endpoint) ||
        !snag_strcpy(
            hosting ? local.irc.listen : local.irc.clients[0], sizeof(local.irc.listen), endpoint))
        goto fail;
    if (snag_wakeup_create(owner->wake) < 0) goto fail;
    if (streams) {
        rc = snag_irc_core_open_streams(&owner->core, &local, cwd, streams, transfer, contact,
            receive_event,
            trace, owner, error, error_size);
    } else {
        rc = snag_irc_core_open(&owner->core, &local, cwd, true, receive_event, trace, owner,
            error, error_size);
    }
    if (rc < 0) goto fail;
    if ((!contact && !empty_history &&
            snag_irc_core_copy_history(owner->core, irc->history, hosting) < 0) ||
        snag_irc_core_view(owner->core, &owner->view) < 0)
        goto fail;
    if (irc->conversations_bound && snag_irc_core_bind(owner->core, NULL, owner->endpoint, 1u) < 0)
        goto fail;
    snag_irc_core_defer(owner->core);
    owner->sent = owner->view;
    owner->target.revision = owner->view.revision;
    memcpy(owner->routing_room, owner->view.room, sizeof(owner->routing_room));
    if (hosting && !contact) {
        memmove(irc->owners + 1u, irc->owners, irc->owner_count * sizeof(*irc->owners));
        irc->owners[0] = owner;
    } else {
        irc->owners[irc->owner_count] = owner;
    }
    ++irc->owner_count;
    ++irc->routing_revision;
    ++irc->destinations_generation;
    irc->identity_changed = true;
    return 0;
fail:
    free_owner(owner);
    return -1;
}

int
snag_irc_add(struct snag_irc *irc, const struct snag_config *config, const char *cwd, bool hosting,
    const char *endpoint, char *error, size_t error_size)
{
    if (irc->streams_only)
        return snag_fail(error, error_size, EPERM, "managed IRC requires admitted streams");
    return add_owner(irc, config, cwd, hosting, endpoint, NULL, 0u, false, false,
        error, error_size);
}

#ifdef __linux__
static int
connected_stream(int fd, struct stat *identity)
{
    struct sockaddr_storage peer;
    socklen_t address_size = sizeof(peer);
    int type;
    socklen_t type_size = sizeof(type);

    if (fstat(fd, identity) < 0 ||
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) < 0 ||
        type_size != sizeof(type) || type != SOCK_STREAM ||
        getpeername(fd, (struct sockaddr *)&peer, &address_size) < 0 ||
        address_size < sizeof(peer.ss_family) || peer.ss_family != AF_UNIX)
        return -1;
    return 0;
}

static int
prepare_stream(int fd, struct stat *identity)
{
    if (snag_fd_cloexec(fd) < 0 || connected_stream(fd, identity) < 0) return -1;
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int
attach_streams(struct snag_irc *irc, const struct snag_config *config, const char *cwd,
    enum snag_irc_stream_side side, const char *endpoint, struct snag_irc_streams streams,
    uint64_t transfer, bool contact, bool empty_history, char *error, size_t error_size)
{
    struct stat agent, operator;
    bool admitted = false;
    int rc;

    if (!irc || !irc->streams_only || !config || !cwd || !endpoint ||
        (side != SNAG_IRC_STREAM_HOST && side != SNAG_IRC_STREAM_CLIENT)) {
        rc = snag_fail(error, error_size, EINVAL, "invalid managed IRC stream request");
    } else if ((!contact && irc->owner_count) || irc->stopping || irc->failure) {
        rc = snag_fail(error, error_size, EBUSY, "managed IRC is not ready for a stream pair");
    } else if (prepare_stream(streams.agent_fd, &agent) < 0 ||
        prepare_stream(streams.operator_fd, &operator) < 0 ||
        (agent.st_dev == operator.st_dev && agent.st_ino == operator.st_ino)) {
        rc = snag_fail(error, error_size, EINVAL, "managed IRC needs two distinct Unix streams");
    } else {
        admitted = true;
        rc = add_owner(irc, config, cwd, side == SNAG_IRC_STREAM_HOST, endpoint, &streams,
            transfer, contact, empty_history, error, error_size);
    }

    int saved = errno;
    if (admitted && rc < 0) {
        if (streams.agent_fd >= 0) (void)shutdown(streams.agent_fd, SHUT_RDWR);
        if (streams.operator_fd >= 0) (void)shutdown(streams.operator_fd, SHUT_RDWR);
    }
    if (streams.agent_fd >= 0) (void)close(streams.agent_fd);
    if (streams.operator_fd >= 0 && streams.operator_fd != streams.agent_fd)
        (void)close(streams.operator_fd);
    errno = saved;
    return rc;
}

int
snag_irc_attach_streams(struct snag_irc *irc, const struct snag_config *config, const char *cwd,
    enum snag_irc_stream_side side, const char *endpoint, struct snag_irc_streams streams,
    char *error, size_t error_size)
{
    return attach_streams(irc, config, cwd, side, endpoint, streams, 0u, false, false,
        error, error_size);
}

/* Space for the valid packet. Linux discards rights beyond the available
 * space; refusal must still account for every descriptor it installed. */
#define CUSTODY_CONTROL_BYTES (CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(2u * sizeof(int)))
#define CUSTODY_FD_MAX (CUSTODY_CONTROL_BYTES / sizeof(int))

/* Linux can also install a pidfd if the inherited socket enabled SO_PASSPIDFD. */
#ifndef SCM_PIDFD
#define SCM_PIDFD 4
#endif

struct contact_custody {
    struct snag_irc_custody_record offer;
    struct snag_irc_streams held;
    bool active;
};

enum room_phase { ROOM_UNSELECTED, ROOM_PREPARED, ROOM_RUNNING, ROOM_HELD, ROOM_RELEASED };

struct snag_irc_custody {
    struct ucred creator;
    struct stat writer_lock;
    struct snag_irc_custody_record last_offer;
    struct snag_irc_custody_transfer {
        uint64_t number;
        struct snag_irc_custody_identity streams[2u];
    } transfers[SNAG_IRC_SERVER_PEERS / 2u];
    struct contact_custody contacts[SNAG_CONFIG_IRC_CLIENT_MAX];
    uint64_t last_contact_transfer;
    size_t transfer_count;
    bool active;
    bool running;
    bool run_acknowledged;
    enum room_phase room_phase;
    uint64_t room_epoch;
    int room_latch;
    bool room_latch_dead;
    bool room_reconnect;
    struct snag_irc_custody_identity room_latch_identity;
    atomic_bool control_busy, recovery_held;
    struct snag_irc_streams held;
    int control;
    int deferred[CUSTODY_FD_MAX];
    size_t deferred_count;
};

struct custody_rights {
    int fd[CUSTODY_FD_MAX];
    size_t count;
};

static bool
same_custody_file(const struct stat *left, const struct stat *right)
{
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino;
}

static uint64_t
custody_number(const unsigned char bytes[8u])
{
    uint64_t value;
    memcpy(&value, bytes, sizeof(value));
    return le64toh(value);
}

static void
custody_number_write(unsigned char bytes[8u], uint64_t value)
{
    value = htole64(value);
    memcpy(bytes, &value, sizeof(value));
}

static bool
custody_zero(const void *data, size_t size)
{
    const unsigned char *bytes = data;
    for (size_t i = 0u; i < size; ++i)
        if (bytes[i]) return false;
    return true;
}

static void
close_custody_stream(int fd)
{
    if (fd < 0) return;
    (void)shutdown(fd, SHUT_RDWR);
    (void)close(fd);
}

static void
release_custody_pair(struct snag_irc_custody *custody)
{
    close_custody_stream(custody->held.agent_fd);
    close_custody_stream(custody->held.operator_fd);
    custody->held = (struct snag_irc_streams){-1, -1};
}

static void
close_contact_offer(struct contact_custody *contact)
{
    if (!contact->offer.endpoint[0]) return;
    close_custody_stream(contact->held.agent_fd);
    close_custody_stream(contact->held.operator_fd);
    contact->held = (struct snag_irc_streams){-1, -1};
}

void
snag_irc_custody_retire(struct snag_irc_custody *custody)
{
    if (!custody) return;
    release_custody_pair(custody);
    for (size_t i = 0u; i < SNAG_CONFIG_IRC_CLIENT_MAX; ++i)
        close_contact_offer(&custody->contacts[i]);
    if (custody->room_latch >= 0) (void)close(custody->room_latch);
    custody->room_latch = -1;
    close_custody_stream(custody->control);
    custody->control = -1;
}

void
snag_irc_custody_free_after_unlock(struct snag_irc_custody *custody)
{
    if (!custody) return;
    snag_irc_custody_retire(custody);
    for (size_t i = 0u; i < custody->deferred_count; ++i)
        (void)close(custody->deferred[i]);
    free(custody);
}

static void
refuse_custody_rights(struct snag_irc_custody *custody, const struct custody_rights *rights)
{
    for (size_t i = 0u; i < rights->count; ++i) {
        int fd = rights->fd[i];
        struct stat identity;

        /* Closing any descriptor of this inode drops the process's POSIX
         * lock. Hold aliases, including uncertain identities, until unlock.
         * This is the only refused packet before the control is retired. */
        if (fstat(fd, &identity) < 0 || same_custody_file(&identity, &custody->writer_lock))
            custody->deferred[custody->deferred_count++] = fd;
        else
            (void)close(fd);
    }
}

static int
custody_send(int fd, const struct snag_irc_custody_record *record)
{
    ssize_t sent = send(fd, record, sizeof(*record), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent < 0) return -1;
    return (size_t)sent == sizeof(*record) ? 0 : snag_errno(EPROTO);
}

static int
custody_peer(int fd, struct ucred *creator, bool credentials)
{
    struct sockaddr_un address;
    socklen_t address_size = sizeof(address);
    socklen_t size = sizeof(*creator);
    int setting;
    socklen_t setting_size = sizeof(setting);

    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &setting, &setting_size) < 0 ||
        setting_size != sizeof(setting) || setting != SOCK_SEQPACKET ||
        getsockname(fd, (struct sockaddr *)&address, &address_size) < 0 ||
        address_size != offsetof(struct sockaddr_un, sun_path) || address.sun_family != AF_UNIX)
        return snag_errno(EINVAL);
    address_size = sizeof(address);
    setting_size = sizeof(setting);
    if (getpeername(fd, (struct sockaddr *)&address, &address_size) < 0 ||
        address_size != offsetof(struct sockaddr_un, sun_path) || address.sun_family != AF_UNIX ||
        (credentials && (getsockopt(fd, SOL_SOCKET, SO_PASSCRED, &setting, &setting_size) < 0 ||
            setting_size != sizeof(setting) || setting != 1)))
        return snag_errno(EINVAL);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, creator, &size) < 0 || size != sizeof(*creator) ||
        creator->pid <= 0 || creator->uid != geteuid())
        return snag_errno(EACCES);
    return 0;
}

int
snag_irc_custody_prepare(int control_fd)
{
    struct ucred creator;
    if (custody_peer(control_fd, &creator, true) < 0) return -1;
    return snag_fd_cloexec(control_fd);
}

int
snag_irc_custody_open_version(struct snag_irc_custody **out, int control_fd, int writer_lock_fd,
    const char *session, const char *instance, unsigned int version)
{
    if (!out) return snag_errno(EINVAL);
    *out = NULL;
    if ((version != SNAG_IRC_CUSTODY_VERSION && version != SNAG_IRC_CUSTODY_VERSION_2) ||
        !session || !instance || !snag_hex_is_lower(session, SNAG_ID_HEX_LEN) ||
        !snag_hex_is_lower(instance, SNAG_ID_HEX_LEN))
        return snag_errno(EINVAL);
    struct ucred creator;
    struct stat lock;
    if (custody_peer(control_fd, &creator, true) < 0 || snag_fd_cloexec(control_fd) < 0 ||
        fstat(writer_lock_fd, &lock) < 0)
        return -1;
    if (!S_ISREG(lock.st_mode) || lock.st_uid != geteuid()) return snag_errno(EINVAL);
    struct snag_irc_custody *custody = calloc(1u, sizeof(*custody));
    if (!custody) return -1;
    custody->creator = creator;
    custody->writer_lock = lock;
    custody->control = control_fd;
    custody->room_latch = -1;
    custody->held = (struct snag_irc_streams){-1, -1};
    atomic_init(&custody->control_busy, false);
    atomic_init(&custody->recovery_held, false);
    custody->last_offer.version = (unsigned char)version;
    custody->last_offer.operation = SNAG_IRC_CUSTODY_REGISTER;
    memcpy(custody->last_offer.session, session, SNAG_ID_HEX_LEN);
    memcpy(custody->last_offer.instance, instance, SNAG_ID_HEX_LEN);
    if (custody_send(control_fd, &custody->last_offer) < 0) {
        int saved = errno;
        (void)shutdown(control_fd, SHUT_RDWR);
        free(custody);
        return snag_errno(saved);
    }
    *out = custody;
    return 0;
}

int
snag_irc_custody_open(struct snag_irc_custody **out, int control_fd, int writer_lock_fd,
    const char *session, const char *instance)
{
    return snag_irc_custody_open_version(out, control_fd, writer_lock_fd, session, instance,
        SNAG_IRC_CUSTODY_VERSION);
}

static bool
custody_ancillary(struct snag_irc_custody *custody, struct msghdr *msg,
    struct custody_rights *rights)
{
    bool valid = !(msg->msg_flags & (MSG_TRUNC | MSG_CTRUNC));
    bool authenticated = false;
    bool saw_credentials = false;
    bool saw_rights = false;

    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
        size_t offset = (unsigned char *)cmsg - (unsigned char *)msg->msg_control;
        if (cmsg->cmsg_len < CMSG_LEN(0u) || cmsg->cmsg_len > msg->msg_controllen - offset)
            return false;
        size_t length = cmsg->cmsg_len - CMSG_LEN(0u);
        if (cmsg->cmsg_level != SOL_SOCKET) {
            valid = false;
        } else if (cmsg->cmsg_type == SCM_RIGHTS || cmsg->cmsg_type == SCM_PIDFD) {
            size_t count = length / sizeof(int);
            if (count > CUSTODY_FD_MAX - rights->count) return false;
            memcpy(rights->fd + rights->count, CMSG_DATA(cmsg), count * sizeof(int));
            rights->count += count;
            if (cmsg->cmsg_type != SCM_RIGHTS || saw_rights ||
                (length != sizeof(int) && length != 2u * sizeof(int)))
                valid = false;
            saw_rights = true;
        } else if (cmsg->cmsg_type == SCM_CREDENTIALS) {
            struct ucred sender;
            if (saw_credentials || length != sizeof(sender)) {
                valid = false;
            } else {
                memcpy(&sender, CMSG_DATA(cmsg), sizeof(sender));
                authenticated = sender.pid == custody->creator.pid &&
                    sender.uid == custody->creator.uid && sender.gid == custody->creator.gid;
            }
            saw_credentials = true;
        } else {
            valid = false;
        }
    }
    return valid && authenticated;
}

static bool
room_control(unsigned char operation)
{
    return operation == SNAG_IRC_ROOM_PREPARE || operation == SNAG_IRC_ROOM_RUN ||
        operation == SNAG_IRC_ROOM_RELEASE || operation == SNAG_IRC_ROOM_HOLD;
}

static bool
custody_scope(const struct snag_irc_custody *custody, const struct snag_irc_custody_record *record)
{
    const struct snag_irc_custody_record *last = &custody->last_offer;
    const char *end = memchr(record->endpoint, '\0', sizeof(record->endpoint));

    return record->version == last->version &&
        !memcmp(record->session, last->session, sizeof(last->session)) &&
        !memcmp(record->instance, last->instance, sizeof(last->instance)) &&
        (record->side == SNAG_IRC_STREAM_HOST || record->side == SNAG_IRC_STREAM_CLIENT) &&
        end && custody_zero(end, sizeof(record->endpoint) - (size_t)(end - record->endpoint)) &&
        snag_irc_stream_endpoint_valid(record->endpoint) &&
        (room_control(record->operation) ?
            custody_zero(&record->streams[1], sizeof(record->streams[1])) :
            custody_zero(record->streams, sizeof(record->streams)));
}

static bool
custody_v2(const struct snag_irc_custody *custody)
{
    return custody->last_offer.version == SNAG_IRC_CUSTODY_VERSION_2;
}

static bool
custody_bound_endpoint(
    const struct snag_irc_custody *custody, const struct snag_irc_custody_record *record)
{
    return record->side == custody->last_offer.side &&
        !memcmp(record->endpoint, custody->last_offer.endpoint, sizeof(record->endpoint));
}

static struct snag_irc_custody_identity
custody_identity(const struct stat *info)
{
    struct snag_irc_custody_identity identity;
    custody_number_write(identity.device, (uint64_t)info->st_dev);
    custody_number_write(identity.inode, (uint64_t)info->st_ino);
    return identity;
}

static bool
same_custody_pair(const struct snag_irc_custody_identity a[2u],
    const struct snag_irc_custody_identity b[2u])
{
    for (size_t x = 0u; x < 2u; ++x)
        for (size_t y = 0u; y < 2u; ++y)
            if (!memcmp(&a[x], &b[y], sizeof(a[x]))) return true;
    return false;
}

static bool
contact_streams_owned(const struct snag_irc_custody *custody,
    const struct snag_irc_custody_identity pair[2u])
{
    for (size_t i = 0u; i < SNAG_CONFIG_IRC_CLIENT_MAX; ++i) {
        const struct contact_custody *contact = &custody->contacts[i];
        if ((contact->active || (contact->offer.endpoint[0] && contact->held.agent_fd >= 0)) &&
            same_custody_pair(pair, contact->offer.streams)) return true;
    }
    return false;
}

static int
accept_custody_offer(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    struct custody_rights *rights)
{
    struct stat agent;
    struct stat operator;

    if (rights->count != 2u || custody->held.agent_fd >= 0 ||
        (custody->room_epoch && (!custody_bound_endpoint(custody, record) ||
            (custody->room_phase != ROOM_PREPARED && custody->room_phase != ROOM_RUNNING))) ||
        (custody->active && (!custody_v2(custody) || record->side != SNAG_IRC_STREAM_HOST ||
            !custody_bound_endpoint(custody, record))) ||
        custody->transfer_count == sizeof(custody->transfers) / sizeof(*custody->transfers) ||
        custody_number(record->transfer) <= custody_number(custody->last_offer.transfer) ||
        connected_stream(rights->fd[0], &agent) < 0 ||
        connected_stream(rights->fd[1], &operator) < 0 ||
        same_custody_file(&agent, &operator))
        return snag_errno(EPROTO);
    struct snag_irc_custody_identity identities[2u] = {
        custody_identity(&agent), custody_identity(&operator)};
    for (size_t i = 0u; i < custody->transfer_count; ++i) {
        if (same_custody_pair(identities, custody->transfers[i].streams))
            return snag_errno(EPROTO);
    }
    if (contact_streams_owned(custody, identities)) return snag_errno(EPROTO);
    custody->held = (struct snag_irc_streams){rights->fd[0], rights->fd[1]};
    rights->count = 0;
    memcpy(record->streams, identities, sizeof(identities));
    custody->last_offer = *record;
    record->operation = SNAG_IRC_CUSTODY_ACCEPTED;
    return custody_send(custody->control, record);
}

static bool
custody_exact_offer(const struct snag_irc_custody *custody,
    const struct snag_irc_custody_record *record, const struct custody_rights *rights)
{
    const struct snag_irc_custody_record *last = &custody->last_offer;
    return !rights->count && custody_bound_endpoint(custody, record) &&
        !memcmp(record->transfer, last->transfer, sizeof(last->transfer));
}

static struct irc_owner *
contact_owner(const struct snag_irc *irc, const char *endpoint)
{
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->contact && !strcmp(owner->endpoint, endpoint)) return owner;
    }
    return NULL;
}

static int
release_contact(struct contact_custody *contact, struct snag_irc *irc)
{
    close_contact_offer(contact);
    if (contact->active && snag_irc_remove(irc, contact->offer.side == SNAG_IRC_STREAM_HOST,
            contact->offer.endpoint, NULL, 0u) < 0)
        return -1;
    contact->active = false;
    return 0;
}

static int
release_contacts(struct snag_irc_custody *custody, struct snag_irc *irc)
{
    for (size_t i = 0u; i < SNAG_CONFIG_IRC_CLIENT_MAX; ++i)
        if (release_contact(&custody->contacts[i], irc) < 0) return -1;
    return 0;
}

static int
offer_contact(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    struct custody_rights *rights, bool ready)
{
    struct stat agent, operator;
    if (rights->count != 2u || connected_stream(rights->fd[0], &agent) < 0 ||
        connected_stream(rights->fd[1], &operator) < 0 || same_custody_file(&agent, &operator))
        return snag_errno(EPROTO);

    struct snag_irc_custody_identity identities[2u] = {
        custody_identity(&agent), custody_identity(&operator)};
    bool owned = same_custody_pair(identities, custody->last_offer.streams) ||
        contact_streams_owned(custody, identities);
    for (size_t i = 0u; i < custody->transfer_count; ++i)
        owned |= same_custody_pair(identities, custody->transfers[i].streams);

    struct contact_custody *slot = NULL;
    uint64_t transfer = custody_number(record->transfer);
    for (size_t i = 0u; i < SNAG_CONFIG_IRC_CLIENT_MAX; ++i) {
        struct contact_custody *item = &custody->contacts[i];
        if (!strcmp(item->offer.endpoint, record->endpoint)) ready = false;
        if (!item->offer.endpoint[0] || (!item->active && item->held.agent_fd < 0 &&
                (!slot || custody_number(item->offer.transfer) <
                    custody_number(slot->offer.transfer)))) {
            slot = item;
        }
    }
    if (!ready || !slot || owned || transfer <= custody->last_contact_transfer ||
        !strcmp(record->endpoint, custody->last_offer.endpoint)) {
        /* These are proven sockets, but may be aliases of a current pair. */
        for (size_t i = 0u; i < rights->count; ++i) (void)close(rights->fd[i]);
        rights->count = 0u;
        record->operation = SNAG_IRC_CONTACT_PENDING;
        return custody_send(custody->control, record);
    }

    custody->last_contact_transfer = transfer;
    slot->held = (struct snag_irc_streams){rights->fd[0], rights->fd[1]};
    rights->count = 0;
    memcpy(record->streams, identities, sizeof(identities));
    slot->offer = *record;
    record->operation = SNAG_IRC_CONTACT_ACCEPTED;
    return custody_send(custody->control, record);
}

static int
contact_control(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    struct custody_rights *rights, struct snag_irc *irc, const struct snag_config *config,
    const char *cwd, bool ready)
{
    if (!custody_number(record->transfer)) return snag_errno(EPROTO);
    if (!snag_irc_contact_labels(record->endpoint, NULL)) {
        /* Legacy opaque contacts remain recognizable in history only. */
        if (!snag_irc_contact_endpoint(record->endpoint)) return snag_errno(EPROTO);
        if (record->operation == SNAG_IRC_CONTACT_OFFER)
            return offer_contact(custody, record, rights, false);
        if (rights->count) return snag_errno(EPROTO);
        record->operation = SNAG_IRC_CONTACT_PENDING;
        return custody_send(custody->control, record);
    }
    if (record->operation == SNAG_IRC_CONTACT_OFFER)
        return offer_contact(custody, record, rights, ready);
    if (rights->count) return snag_errno(EPROTO);

    unsigned char operation = record->operation;
    record->operation = SNAG_IRC_CONTACT_PENDING;
    for (size_t i = 0u; i < SNAG_CONFIG_IRC_CLIENT_MAX; ++i) {
        struct contact_custody *contact = &custody->contacts[i];
        if (contact->offer.side != record->side ||
            memcmp(contact->offer.transfer, record->transfer, sizeof(record->transfer)) ||
            strcmp(contact->offer.endpoint, record->endpoint))
            continue;

        if (operation == SNAG_IRC_CONTACT_RELEASE) {
            if (release_contact(contact, irc) < 0) return -1;
            record->operation = SNAG_IRC_CONTACT_RELEASED;
        } else if (ready && operation == SNAG_IRC_CONTACT_ACTIVATE &&
            contact->held.agent_fd >= 0) {
            struct snag_irc_streams streams = contact->held;
            contact->held = (struct snag_irc_streams){-1, -1};
            if (attach_streams(irc, config, cwd, record->side, record->endpoint, streams, 0u,
                    true, false, NULL, 0u) < 0)
                return -1;
            struct irc_owner *owner = contact_owner(irc, record->endpoint);
            if (!owner) return snag_errno(EPROTO);
            snag_irc_core_watch_streams(owner->core, custody->control, &owner->streams_retired,
                &custody->control_busy, -1, NULL);
            contact->active = true;
            if (start_owners(irc) < 0) return -1;
            record->operation = SNAG_IRC_CONTACT_ACTIVATED;
        } else if (ready && operation == SNAG_IRC_CONTACT_PROBE && contact->active) {
            struct irc_owner *owner = contact_owner(irc, record->endpoint);
            struct irc_request request = {.contact_probe = true};
            if (owner && request_owner(owner, &request) == 1)
                record->operation = SNAG_IRC_CONTACT_READY;
        }
        break;
    }
    return custody_send(custody->control, record);
}

static int remove_owner(struct snag_irc *, bool, const char *, char *, size_t, bool);
static int retire_custody_owner(struct snag_irc_custody *, struct snag_irc *, bool);

static int
accept_custody_release(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    const struct custody_rights *rights, struct snag_irc *irc)
{
    if ((!custody->active && custody->held.agent_fd < 0) || rights->count ||
        !custody_bound_endpoint(custody, record)) {
        return snag_errno(EPROTO);
    }

    uint64_t transfer = custody_number(record->transfer);
    bool exact = custody_exact_offer(custody, record, rights);
    if (custody->room_epoch && (!transfer ||
            (custody->room_phase != ROOM_RUNNING && custody->room_phase != ROOM_PREPARED)))
        return snag_errno(EPROTO);
    if (!custody_v2(custody)) {
        if (!exact) return snag_errno(EPROTO);
        release_custody_pair(custody);
        custody->active = false;
    } else if (!transfer || (record->side == SNAG_IRC_STREAM_CLIENT && exact)) {
        if (release_contacts(custody, irc) < 0 ||
            retire_custody_owner(custody, irc, false) < 0) return -1;
        release_custody_pair(custody);
        custody->active = false;
        custody->transfer_count = 0u;
        custody->run_acknowledged = false;
    } else if (exact && custody->held.agent_fd >= 0) {
        release_custody_pair(custody);
    } else if (record->side == SNAG_IRC_STREAM_HOST) {
        size_t index = 0u;
        while (index < custody->transfer_count && custody->transfers[index].number != transfer)
            ++index;
        struct irc_owner *host = host_owner(irc);
        if (index == custody->transfer_count || !host) return snag_errno(EPROTO);
        struct irc_request request = {.peer_transfer = transfer};
        if (request_owner(host, &request) < 0) return -1;
        custody->transfers[index] = custody->transfers[--custody->transfer_count];
    } else {
        return snag_errno(EPROTO);
    }
    record->operation = SNAG_IRC_CUSTODY_RELEASED;
    return custody_send(custody->control, record);
}

static int
activate_custody(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    const struct custody_rights *rights, struct snag_irc *irc, const struct snag_config *config,
    const char *cwd)
{
    if (custody->held.agent_fd < 0 ||
        !custody_exact_offer(custody, record, rights)) {
        return snag_errno(EPROTO);
    }
    struct snag_irc_streams streams = custody->held;
    custody->held = (struct snag_irc_streams){-1, -1};
    char error[128] = {0};
    uint64_t transfer = custody_v2(custody) && record->side == SNAG_IRC_STREAM_HOST ?
        custody_number(record->transfer) : 0u;
    if (custody->active) {
        struct irc_owner *host = host_owner(irc);
        struct stat agent, operator;
        struct irc_request request = {.peer_streams = &streams, .peer_transfer = transfer};
        if (!host || !transfer || prepare_stream(streams.agent_fd, &agent) < 0 ||
            prepare_stream(streams.operator_fd, &operator) < 0 ||
            request_owner(host, &request) < 0) {
            close_custody_stream(streams.agent_fd);
            close_custody_stream(streams.operator_fd);
            return -1;
        }
    } else {
        if (attach_streams(irc, config, cwd, record->side, record->endpoint,
                streams, transfer, false, custody->room_epoch > 1u, error, sizeof(error)) < 0)
            return -1;
        struct irc_owner *owner = irc->owners[0];
        snag_irc_core_watch_streams(owner->core, custody->control, &owner->streams_retired,
            custody_v2(custody) ? &custody->control_busy : NULL,
            custody->room_latch, &custody->recovery_held);
        custody->active = true;
        if (custody_v2(custody) && start_owners(irc) < 0) return -1;
    }
    if (transfer) {
        struct snag_irc_custody_transfer *peer = &custody->transfers[custody->transfer_count++];
        peer->number = transfer;
        memcpy(peer->streams, custody->last_offer.streams, sizeof(peer->streams));
    }
    record->operation = SNAG_IRC_CUSTODY_ACTIVATED;
    return custody_send(custody->control, record);
}

static bool
custody_pending(const struct snag_irc_custody *custody)
{
    if (custody->control < 0) return false;
    snag_socket_event fd = {.fd = custody->control, .events = SNAG_NET_READ};
    int rc;
    do {
        rc = snag_socket_poll(&fd, 1u, 0);
    } while (rc < 0 && errno == EINTR);
    return rc != 0;
}

int
snag_irc_custody_fd(const struct snag_irc_custody *custody)
{
    return custody ? custody->control : -1;
}

bool
snag_irc_custody_attached(const struct snag_irc_custody *custody, const struct snag_irc *irc)
{
    return custody && custody->active && custody->control >= 0 && irc && irc->owner_count &&
        !atomic_load(&irc->owners[0]->streams_retired);
}

enum room_latch_state { LATCH_DEAD, LATCH_BLANK, LATCH_OPEN, LATCH_INVALID };

static bool
room_socket_live(int fd)
{
    const short dead = POLLHUP | POLLRDHUP | POLLERR | POLLNVAL;
    struct pollfd event = {.fd = fd, .events = POLLRDHUP};
    int rc;
    do {
        rc = poll(&event, 1u, 0);
    } while (rc < 0 && errno == EINTR);
    return fd >= 0 && rc >= 0 && !(event.revents & dead);
}

static enum room_latch_state
room_latch_state(int fd)
{
    unsigned char bytes[2u];
    if (!room_socket_live(fd)) return LATCH_DEAD;
    ssize_t count;
    do {
        count = recv(fd, bytes, sizeof(bytes), MSG_PEEK | MSG_DONTWAIT);
    } while (count < 0 && errno == EINTR);
    enum room_latch_state state = count == 0 ? LATCH_DEAD : LATCH_INVALID;
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) state = LATCH_BLANK;
    if (count == 1 && bytes[0] == 1u) state = LATCH_OPEN;
    return room_socket_live(fd) ? state : LATCH_DEAD;
}

static enum room_latch_state
custody_room_latch(struct snag_irc_custody *custody)
{
    if (custody->room_latch_dead) return LATCH_DEAD;
    enum room_latch_state state = room_latch_state(custody->room_latch);
    if (!room_socket_live(custody->control) || state == LATCH_DEAD || state == LATCH_INVALID) {
        custody->room_latch_dead = true;
        return LATCH_DEAD;
    }
    return state;
}

void
snag_irc_custody_enable_room_reconnect(struct snag_irc_custody *custody)
{
    custody->room_reconnect = custody_v2(custody);
}

void
snag_irc_custody_finish_recovery(struct snag_irc_custody *custody)
{
    if (custody) atomic_store(&custody->recovery_held, false);
}

bool
snag_irc_custody_room_selected(const struct snag_irc_custody *custody)
{
    return custody && custody->room_epoch;
}

bool
snag_irc_custody_room_held(struct snag_irc_custody *custody)
{
    return snag_irc_custody_room_selected(custody) &&
        (custody->room_phase != ROOM_RUNNING || custody_room_latch(custody) != LATCH_OPEN);
}

bool
snag_irc_custody_live(struct snag_irc_custody *custody, const struct snag_irc *irc)
{
    return snag_irc_custody_attached(custody, irc) && !atomic_load(&custody->control_busy) &&
        !custody_pending(custody) && !snag_irc_custody_room_held(custody);
}

static bool
custody_matches_room_owner(const struct snag_irc_custody *custody, const struct snag_irc *irc,
    const char *endpoint, const char *connection, uint64_t generation)
{
    if (!irc || !irc->owner_count || !custody_v2(custody) ||
        strcmp(endpoint, custody->last_offer.endpoint))
        return false;
    const struct irc_owner *owner = irc->owners[0];
    return !owner->contact && !strcmp(endpoint, owner->endpoint) &&
        !strcmp(connection, owner->view.connection) && generation == owner->view.generation;
}

bool
snag_irc_custody_matches_room(const struct snag_irc_custody *custody, const struct snag_irc *irc,
    const char *endpoint, const char *connection, uint64_t generation)
{
    return snag_irc_custody_attached(custody, irc) &&
        custody_matches_room_owner(custody, irc, endpoint, connection, generation);
}

bool
snag_irc_custody_matches_room_retirement(const struct snag_irc_custody *custody,
    const struct snag_irc *irc, const struct snag_irc_event *event)
{
    return event->stream_retired && event->local && !event->historical && event->routed &&
        event->kind == SNAG_IRC_DISCONNECTED && !event->route.joined &&
        (event->route.kind == SNAG_IRC_CONNECTION_EVENTS ||
            (event->route.kind == SNAG_IRC_CHANNEL && !strcmp(event->room, "#team") &&
                !strcmp(event->route.target, "#team"))) &&
        custody && custody->active && custody->room_epoch && custody->room_latch >= 0 &&
        room_socket_live(custody->control) && room_latch_state(custody->room_latch) == LATCH_DEAD &&
        custody_matches_room_owner(custody, irc, event->endpoint, event->route.connection,
            event->route.generation) && atomic_load(&irc->owners[0]->streams_retired);
}

bool
snag_irc_custody_running(struct snag_irc_custody *custody)
{
    return custody && custody->running && !snag_irc_custody_room_held(custody);
}

bool
snag_irc_custody_run_current(struct snag_irc_custody *custody, const struct snag_irc *irc)
{
    return snag_irc_custody_attached(custody, irc) && custody->run_acknowledged &&
        !snag_irc_custody_room_held(custody);
}

static int
accept_custody_run(struct snag_irc_custody *custody, struct snag_irc *irc,
    struct snag_irc_custody_record *record, const struct custody_rights *rights, bool run_ready)
{
    if (custody->room_epoch || rights->count || custody_number(record->transfer) ||
        custody->held.agent_fd >= 0 || !custody_bound_endpoint(custody, record) ||
        !snag_irc_custody_attached(custody, irc))
        return snag_errno(EPROTO);
    if (!custody->run_acknowledged) {
        struct irc_request request = {
            .joined_pairs = record->side == SNAG_IRC_STREAM_HOST ? custody->transfer_count : 1u};
        if ((!custody->running && !run_ready) || !request.joined_pairs ||
            request_owner(irc->owners[0], &request) != 1)
            return snag_errno(EPROTO);
    }
    record->operation = SNAG_IRC_CUSTODY_RUNNING;
    if (custody_send(custody->control, record) < 0) return -1;
    custody->run_acknowledged = true;
    custody->running = true;
    return 0;
}

static int
retire_custody_owner(struct snag_irc_custody *custody, struct snag_irc *irc, bool recovery_release)
{
    if (!irc || !irc->owner_count) return 0;
    const struct snag_irc_custody_record *last = &custody->last_offer;
    return remove_owner(irc, last->side == SNAG_IRC_STREAM_HOST, last->endpoint, NULL, 0u,
        recovery_release);
}

static int
room_reply(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    unsigned char operation)
{
    record->operation = operation;
    return custody_send(custody->control, record);
}

static bool
room_latch_offer(struct snag_irc_custody *custody, int fd,
    const struct snag_irc_custody_identity *expected)
{
    struct ucred peer;
    struct stat control, latch;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK) || fstat(fd, &latch) < 0 ||
        fstat(custody->control, &control) < 0 || same_custody_file(&latch, &control) ||
        custody_peer(fd, &peer, false) < 0 || peer.pid != custody->creator.pid ||
        peer.uid != custody->creator.uid || peer.gid != custody->creator.gid)
        return false;
    struct snag_irc_custody_identity identity = custody_identity(&latch);
    return !memcmp(&identity, expected, sizeof(identity));
}

static int
prepare_room(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    struct custody_rights *rights, bool idle)
{
    uint64_t epoch = custody_number(record->transfer);
    bool initial = custody->room_phase == ROOM_UNSELECTED &&
        custody->last_offer.operation == SNAG_IRC_CUSTODY_REGISTER;
    if (rights->count != 1u || epoch <= custody->room_epoch ||
        (!initial && (custody->room_phase != ROOM_RELEASED ||
            !custody_bound_endpoint(custody, record))) ||
        !room_latch_offer(custody, rights->fd[0], &record->streams[0]))
        return snag_errno(EPROTO);

    enum room_latch_state latch = room_latch_state(rights->fd[0]);
    if (latch == LATCH_OPEN || latch == LATCH_INVALID) return snag_errno(EPROTO);
    if (!idle || latch == LATCH_DEAD) {
        (void)close(rights->fd[0]);
        rights->count = 0u;
        return room_reply(custody, record, SNAG_IRC_ROOM_PREPARE_BUSY);
    }
    if (initial) {
        custody->last_offer.side = record->side;
        memcpy(custody->last_offer.endpoint, record->endpoint, sizeof(record->endpoint));
    }
    custody->room_epoch = epoch;
    custody->room_latch = rights->fd[0];
    custody->room_latch_identity = record->streams[0];
    custody->room_latch_dead = false;
    custody->room_phase = ROOM_PREPARED;
    rights->count = 0u;
    return room_reply(custody, record, SNAG_IRC_ROOM_PREPARED);
}

static int
exchange_room(struct snag_irc_custody *custody, struct snag_irc_custody_record *record,
    struct custody_rights *rights, struct snag_irc *irc, bool idle, bool recovery_held,
    int (*verify_retired_room)(void *))
{
    if (record->operation == SNAG_IRC_ROOM_PREPARE) {
        return prepare_room(custody, record, rights, idle);
    }
    if (rights->count || !custody->room_epoch ||
        custody_number(record->transfer) != custody->room_epoch ||
        !custody_bound_endpoint(custody, record) ||
        memcmp(&custody->room_latch_identity, &record->streams[0], sizeof(record->streams[0])))
        return snag_errno(EPROTO);

    enum room_latch_state latch = custody_room_latch(custody);
    switch (record->operation) {
    case SNAG_IRC_ROOM_RUN: {
        if (custody->room_phase != ROOM_PREPARED || latch == LATCH_OPEN) {
            return snag_errno(EPROTO);
        }
        struct irc_request status = {
            .joined_pairs = record->side == SNAG_IRC_STREAM_HOST ? custody->transfer_count : 1u};
        if (latch == LATCH_DEAD || !idle || custody->held.agent_fd >= 0 ||
            !status.joined_pairs || !snag_irc_custody_attached(custody, irc) ||
            request_owner(irc->owners[0], &status) != 1 ||
            custody_room_latch(custody) != LATCH_BLANK)
            return room_reply(custody, record, SNAG_IRC_ROOM_RUN_BUSY);
        custody->room_phase = ROOM_RUNNING;
        custody->run_acknowledged = custody->running = true;
        return room_reply(custody, record, SNAG_IRC_ROOM_RUNNING);
    }
    case SNAG_IRC_ROOM_HOLD:
        if ((custody->room_phase != ROOM_PREPARED && custody->room_phase != ROOM_RUNNING) ||
            latch != LATCH_DEAD)
            return snag_errno(EPROTO);
        custody->room_phase = ROOM_HELD;
        custody->run_acknowledged = false;
        return room_reply(custody, record, SNAG_IRC_ROOM_HELD);
    case SNAG_IRC_ROOM_RELEASE:
        if (custody->room_phase != ROOM_HELD) return snag_errno(EPROTO);
        if (!idle) return room_reply(custody, record, SNAG_IRC_ROOM_RELEASE_BUSY);
        if (recovery_held && (!verify_retired_room ||
                room_latch_state(custody->room_latch) != LATCH_DEAD))
            return snag_errno(EPROTO);
        if (release_contacts(custody, irc) < 0 ||
            retire_custody_owner(custody, irc, recovery_held) < 0) return -1;
        if (recovery_held && verify_retired_room(irc->opaque) < 0) return -1;
        release_custody_pair(custody);
        custody->active = false;
        custody->transfer_count = 0u;
        (void)close(custody->room_latch);
        custody->room_latch = -1;
        custody->room_phase = ROOM_RELEASED;
        return room_reply(custody, record, SNAG_IRC_ROOM_RELEASED);
    default:
        return snag_errno(EPROTO);
    }
}

int
snag_irc_custody_service_contact(struct snag_irc_custody *custody, struct snag_irc *irc,
    const struct snag_config *config, const char *cwd, bool idle, bool run_ready,
    bool contact_ready, bool room_idle, bool recovery_held, int (*verify_retired_room)(void *))
{
    if (!custody || custody->control < 0) return snag_errno(EBADF);
    atomic_store(&custody->recovery_held, recovery_held);
    bool pending = custody_pending(custody);
    contact_ready = contact_ready && custody->run_acknowledged &&
        snag_irc_custody_attached(custody, irc) && !snag_irc_custody_room_held(custody);
    if (!contact_ready && release_contacts(custody, irc) < 0) return -1;
    /* Keep unread control visible to the stream owner until its thread joins. */
    if (!recovery_held && custody->active &&
        (!snag_irc_custody_attached(custody, irc) || (pending && !custody_v2(custody))) &&
        retire_custody_owner(custody, irc, false) < 0) {
        return -1;
    }
    if (!pending) return 0;
    bool setup_idle = room_idle && custody->room_phase == ROOM_PREPARED;
    bool pair_ready = (setup_idle &&
        (!recovery_held || custody_room_latch(custody) == LATCH_BLANK)) || (!recovery_held &&
        (idle || (custody_v2(custody) && custody->active)));
    if (custody_v2(custody)) atomic_store(&custody->control_busy, true);
    struct snag_irc_custody_record record;
    struct custody_rights rights = {0};
    union {
        struct cmsghdr align;
        unsigned char bytes[CUSTODY_CONTROL_BYTES];
    } control;
    struct iovec data = {.iov_base = &record, .iov_len = sizeof(record)};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1u, .msg_control = control.bytes,
        .msg_controllen = sizeof(control.bytes)};
    ssize_t count = recvmsg(custody->control, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    int rc = -1;
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        rc = 0;
    } else if (count >= 0) {
        bool valid = custody_ancillary(custody, &msg, &rights);
        if (!count && !msg.msg_controllen)
            errno = ECONNRESET;
        else if (!valid || (size_t)count != sizeof(record) || !custody_scope(custody, &record))
            errno = EPROTO;
        else if (custody->room_reconnect && room_control(record.operation) && irc &&
            !snag_irc_contact_endpoint(record.endpoint))
            rc = exchange_room(custody, &record, &rights, irc, room_idle, recovery_held,
                verify_retired_room);
        else if (!recovery_held && custody_v2(custody) &&
            (record.operation == SNAG_IRC_CONTACT_OFFER ||
                record.operation == SNAG_IRC_CONTACT_RELEASE ||
                record.operation == SNAG_IRC_CONTACT_ACTIVATE ||
                record.operation == SNAG_IRC_CONTACT_PROBE))
            rc = contact_control(custody, &record, &rights, irc, config, cwd, contact_ready);
        else if (custody_v2(custody) && snag_irc_contact_endpoint(record.endpoint))
            errno = EPROTO;
        else if (record.operation == SNAG_IRC_CUSTODY_OFFER && pair_ready)
            rc = accept_custody_offer(custody, &record, &rights);
        else if (!recovery_held && record.operation == SNAG_IRC_CUSTODY_RELEASE)
            rc = accept_custody_release(custody, &record, &rights, irc);
        else if (record.operation == SNAG_IRC_CUSTODY_ACTIVATE && irc && pair_ready)
            rc = activate_custody(custody, &record, &rights, irc, config, cwd);
        else if (!recovery_held && record.operation == SNAG_IRC_CUSTODY_RUN && custody_v2(custody))
            rc = accept_custody_run(custody, irc, &record, &rights, run_ready);
        else
            errno = EPROTO;
    }
    if (rc == 0) {
        if (custody_v2(custody)) {
            atomic_store(&custody->control_busy, false);
            for (size_t i = 0u; irc && i < irc->owner_count; ++i)
                snag_wakeup_send(irc->owners[i]->wake[1]);
        }
        return count < 0 ? 0 : 1;
    }
    int saved = errno;
    refuse_custody_rights(custody, &rights);
    (void)shutdown(custody->control, SHUT_RDWR);
    if (release_contacts(custody, irc) < 0 ||
        retire_custody_owner(custody, irc, false) < 0) return -1;
    snag_irc_custody_retire(custody);
    return snag_errno(saved);
}

int
snag_irc_custody_service_ready(struct snag_irc_custody *custody, struct snag_irc *irc,
    const struct snag_config *config, const char *cwd, bool idle, bool run_ready)
{
    return snag_irc_custody_service_contact(custody, irc, config, cwd, idle, run_ready, false,
        idle && run_ready, false, NULL);
}

int
snag_irc_custody_service(struct snag_irc_custody *custody, struct snag_irc *irc,
    const struct snag_config *config, const char *cwd, bool idle)
{
    return snag_irc_custody_service_ready(custody, irc, config, cwd, idle, false);
}

int
snag_irc_custody_dispatch(struct snag_irc_custody *custody)
{
    return snag_irc_custody_service(custody, NULL, NULL, NULL, true);
}
#endif /* __linux__ */

int
snag_irc_bind_conversations(struct snag_irc *irc, const json_t *conversations)
{
    if (!irc || irc->conversations_bound ||
        (conversations && !snag_irc_conversations_valid(conversations, UINT64_MAX)))
        return snag_errno(EINVAL);
    for (size_t i = 0u; i < irc->owner_count; ++i)
        if (irc->owners[i]->started) return snag_errno(EBUSY);
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        const char *connection = NULL;
        const char *endpoint = owner->endpoint;
        const char *key;
        json_t *entry;
        uint64_t newest = 0u;
        uint64_t generation = 1u;
        json_object_foreach((json_t *)conversations, key, entry)
        {
            if (!snag_irc_endpoint_equal(owner->endpoint, snag_json_string(entry, "endpoint")))
                continue;
            const char *conversation;
            json_t *item;
            json_object_foreach(json_object_get(entry, "conversations"), conversation, item)
            {
                uint64_t seq = 0u;
                (void)conversation;
                if (snag_json_integer_u64(item, "seq", &seq) < 0) return -1;
                if (seq <= newest) continue;
                newest = seq;
                connection = key;
                endpoint = snag_json_string(entry, "endpoint");
                if (snag_json_integer_u64(entry, "generation", &generation) < 0 ||
                    generation == INT64_MAX)
                    return snag_errno(EOVERFLOW);
                ++generation;
            }
        }
        if (snag_irc_core_bind(owner->core, connection, endpoint, generation) < 0 ||
            snag_irc_core_restore_channels(owner->core, conversations) < 0)
            return -1;
    }
    irc->conversations_bound = true;
    return 0;
}

static int
remove_owner(struct snag_irc *irc, bool hosting, const char *endpoint, char *error,
    size_t error_size, bool recovery_release)
{
    struct irc_owner *owner = NULL;
    struct snag_irc_event event = {.kind = SNAG_IRC_DISCONNECTED};
    size_t index, pending;
    int rc = 0;

    for (index = 0u; index < irc->owner_count; ++index)
        if (irc->owners[index]->hosting == hosting &&
            snag_irc_endpoint_equal(irc->owners[index]->endpoint, endpoint)) {
            owner = irc->owners[index];
            break;
        }
    if (!owner) return 0;
    if (irc->conversations_bound) {
        struct irc_request request = {.retire = true};
        if (start_owners(irc) < 0 || request_owner(owner, &request) < 0)
            return snag_errorf(error, error_size, "cannot finish private sends before removal");
    }
    pthread_mutex_lock(&irc->mutex);
    owner->stopping = true;
    pthread_cond_broadcast(&irc->changed);
    snag_wakeup_send(owner->wake[1]);
    pthread_mutex_unlock(&irc->mutex);
    for (;;) {
        bool done;

        /* Admit accepted records before freeing their source or its identity. */
        if (drain(irc, 25) < 0) {
            rc = -1;
            break;
        }
        pthread_mutex_lock(&irc->mutex);
        done = (!owner->started || owner->finished) && !owner->queued;
        pthread_mutex_unlock(&irc->mutex);
        if (done) break;
    }
    if (owner->started) pthread_join(owner->thread, NULL);
    if (rc < 0) {
        /* Fatal admission failure: close() still owns this retired allocation. */
        owner->started = false;
        return snag_errorf(error, error_size, "cannot drain removed IRC endpoint");
    }
    pending = snag_irc_core_pending(owner->core);
    if (recovery_release && !pending) pending = snag_irc_core_retired_pending(owner->core);
    bool recovery_retired = recovery_release && !owner->contact && !pending;
    event.timestamp_ms = snag_time_ms();
    (void)snag_strcpy(event.endpoint, sizeof(event.endpoint), owner->endpoint);
    (void)snag_strcpy(event.room, sizeof(event.room), owner->view.room);
    (void)snag_strcpy(event.nick, sizeof(event.nick), owner->view.model);
    snag_errorf(event.text, sizeof(event.text),
        pending ? "endpoint removed; discarded %zu unsent transport bytes" : "endpoint removed",
        pending);
    bool contact = owner->contact;
    free_owner(owner);
    memmove(irc->owners + index, irc->owners + index + 1u,
        (--irc->owner_count - index) * sizeof(*irc->owners));
    ++irc->routing_revision;
    ++irc->destinations_generation;
    irc->identity_changed = true;
    if (recovery_retired) return 0;
    if (!contact) snag_irc_core_remember(irc->history, &event);
    return irc->event_fn ? irc->event_fn(irc->opaque, &event) : 0;
}

int
snag_irc_remove(
    struct snag_irc *irc, bool hosting, const char *endpoint, char *error, size_t error_size)
{
    return remove_owner(irc, hosting, endpoint, error, error_size, false);
}

int
snag_irc_preferences(struct snag_irc *irc, const struct snag_config *config, const char *cwd,
    char *error, size_t error_size)
{
    struct snag_irc_core *history = NULL;

    if (snag_irc_core_open(&history, config, cwd, false, NULL, NULL, NULL, error, error_size) < 0)
        return -1;
    if (snag_irc_core_copy_history(history, irc->history, false) < 0) {
        snag_irc_core_close(history);
        return -1;
    }
    snag_irc_core_close(irc->history);
    irc->history = history;
    irc->identity_changed = true;
    return 0;
}

void
snag_irc_roles(const struct snag_irc *irc, struct snag_config *config)
{
    config->irc.listen_explicit = !irc->streams_only && host_owner(irc) != NULL;
    config->irc.client_count = 0u;
    memset(config->irc.clients, 0, sizeof(config->irc.clients));
    if (irc->streams_only) return;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        char *dst =
            owner->hosting ? config->irc.listen : config->irc.clients[config->irc.client_count++];

        (void)snag_strcpy(dst, sizeof(config->irc.listen), owner->endpoint);
    }
}

uint64_t
snag_irc_routing_revision(const struct snag_irc *irc)
{
    return irc ? irc->routing_revision : 0u;
}

uint64_t
snag_irc_destinations_generation(const struct snag_irc *irc)
{
    return irc ? irc->destinations_generation : 0u;
}

static bool
same_identity(const struct snag_irc_config *left, const struct snag_irc_config *right)
{
    return strcmp(left->model_nick, right->model_nick) == 0 &&
           strcmp(left->operator_nick, right->operator_nick) == 0 &&
           left->model_nick_implicit == right->model_nick_implicit &&
           left->operator_nick_implicit == right->operator_nick_implicit;
}

static bool
keep_owner(const struct irc_owner *owner, const struct snag_irc_config *config)
{
    if (!same_identity(&owner->settings, config)) return false;
    if (owner->hosting)
        return config->listen_explicit &&
               snag_irc_endpoint_equal(owner->endpoint, config->listen) &&
               strcmp(owner->settings.room_name, config->room_name) == 0 &&
               owner->settings.history_lines == config->history_lines;
    if (config->listen_explicit && snag_irc_endpoint_equal(owner->endpoint, config->listen))
        return false;
    for (size_t i = 0u; i < config->client_count; ++i)
        if (snag_irc_endpoint_equal(owner->endpoint, config->clients[i])) return true;
    return false;
}

int
snag_irc_configure(struct snag_irc *irc, const struct snag_config *config, const char *cwd,
    char *error, size_t error_size)
{
    size_t next;
    char owned_cwd[SNAG_PATH_MAX_BYTES + 1u];

    if (irc->streams_only)
        return snag_fail(error, error_size, EPERM, "managed IRC requires admitted streams");
    /* Removal callbacks commit session state and replace its borrowed strings. */
    if (!snag_strcpy(owned_cwd, sizeof(owned_cwd), cwd)) return snag_errno(ENAMETOOLONG);
    cwd = owned_cwd;

    for (size_t i = 0u; i < irc->owner_count;) {
        struct irc_owner *owner = irc->owners[i];

        if (keep_owner(owner, &config->irc)) {
            ++i;
        } else if (snag_irc_remove(irc, owner->hosting, owner->endpoint, error, error_size) < 0) {
            return -1;
        }
    }
    if (config->irc.listen_explicit &&
        snag_irc_add(irc, config, cwd, true, config->irc.listen, error, error_size) < 0)
        return -1;
    next = host_owner(irc) ? 1u : 0u;
    for (size_t i = 0u; i < config->irc.client_count; ++i) {
        if (config->irc.listen_explicit &&
            snag_irc_endpoint_equal(config->irc.clients[i], config->irc.listen))
            continue;
        if (snag_irc_add(irc, config, cwd, false, config->irc.clients[i], error, error_size) < 0)
            return -1;
        /* Reorder pointers only; threads and pending records keep their owners. */
        for (size_t j = next; j < irc->owner_count; ++j)
            if (snag_irc_endpoint_equal(irc->owners[j]->endpoint, config->irc.clients[i])) {
                struct irc_owner *owner = irc->owners[j];

                memmove(
                    irc->owners + next + 1u, irc->owners + next, (j - next) * sizeof(*irc->owners));
                irc->owners[next++] = owner;
                break;
            }
    }
    irc->identity_changed = true;
    return snag_irc_preferences(irc, config, cwd, error, error_size);
}

static int
destination_order(const void *left, const void *right)
{
    const struct snag_irc_destination *a = left, *b = right;
    return a->target.id > b->target.id ? 1 : a->target.id < b->target.id ? -1 : 0;
}

void
snag_irc_destinations(const struct snag_irc *irc, struct snag_irc_destinations *out)
{
    memset(out, 0, sizeof(*out));
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        struct snag_irc_destination *item = &out->items[out->count++];
        item->target = owner->target;
        item->contact = owner->contact;
        item->contact_host = owner->contact && owner->hosting;
        memcpy(item->connection, owner->view.connection, sizeof(item->connection));
        item->generation = owner->view.generation;
        item->names_revision = owner->view.names_revision;
        memcpy(item->casemapping, owner->view.casemapping, sizeof(item->casemapping));
        memcpy(item->chantypes, owner->view.chantypes, sizeof(item->chantypes));
        item->joined = owner->view.joined;
        item->connecting = owner->view.connecting;
        (void)snag_strcpy(item->endpoint, sizeof(item->endpoint), owner->endpoint);
        (void)snag_strcpy(item->room, sizeof(item->room), owner->routing_room);
        (void)snag_strcpy(item->model, sizeof(item->model), owner->view.model);
        (void)snag_strcpy(item->operator, sizeof(item->operator), owner->view.operator);
        (void)snag_strcpy(item->nicks, sizeof(item->nicks), owner->view.nicks);
    }
    qsort(out->items, out->count, sizeof(out->items[0]), destination_order);
}

json_t *
snag_irc_names(const struct snag_irc *irc)
{
    json_t *out = json_object();
    if (!out) return NULL;
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        if (!owner->view.connection[0] || !owner->names) continue;
        /* The UI can retain this snapshot after the engine replaces its own. */
        if (json_object_set_new(out, owner->view.connection, json_deep_copy(owner->names)) < 0) {
            json_decref(out);
            return NULL;
        }
    }
    return out;
}

const struct snag_irc_scope *
snag_irc_scope_resolve(const struct snag_irc_scopes *scopes, uint32_t preferred,
    const char *endpoint, char *error, size_t error_size)
{
    const struct snag_irc_scope *selected = NULL;
    for (size_t i = 0u; i < scopes->count; ++i) {
        const struct snag_irc_scope *scope = &scopes->items[i];
        char number[16u];
        (void)snprintf(number, sizeof(number), "%u", scope->target.destination);
        if (*endpoint
                ? (strcmp(endpoint, number) && !snag_irc_endpoint_equal(endpoint, scope->endpoint))
                : (preferred && preferred != scope->target.destination))
            continue;
        if (selected) {
            (void)snag_fail(error, error_size, EINVAL, "select an explicit endpoint/nick");
            return NULL;
        }
        selected = scope;
    }
    if (!selected || !selected->target.connection[0]) {
        (void)snag_fail(error, error_size, ENOENT, "IRC endpoint is unavailable");
        return NULL;
    }
    return selected;
}

void
snag_irc_capture_route(const struct snag_irc *irc, struct snag_irc_route *out)
{
    memset(out, 0, sizeof(*out));
    for (size_t i = 0u; irc && i < irc->owner_count; ++i)
        if (!irc->owners[i]->contact) out->targets[out->count++] = irc->owners[i]->target;
}

bool
snag_irc_event_target(
    const struct snag_irc *irc, const struct snag_irc_event *event, struct snag_irc_target *target)
{
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        if (snag_irc_endpoint_equal(owner->endpoint, event->endpoint) &&
            strcmp(owner->routing_room, event->room) == 0) {
            *target = owner->target;
            return true;
        }
    }
    return false;
}

uint32_t
snag_irc_contact_available(const struct snag_irc *irc, const char *endpoint,
    const char *connection, uint64_t generation)
{
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        if (owner->contact && !strcmp(owner->endpoint, endpoint) &&
            !strcmp(owner->view.connection, connection) && owner->view.generation == generation)
            return owner->view.joined && !atomic_load(&owner->streams_retired) ?
                owner->target.id : 0u;
    }
    return 0u;
}

bool
snag_irc_contact_target_live(const struct snag_irc *irc, uint32_t id)
{
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        if (owner->target.id == id)
            return owner->contact && owner->view.joined && !atomic_load(&owner->streams_retired);
    }
    return false;
}

bool
snag_irc_local_identity(const struct snag_irc *irc, const struct snag_irc_event *event, bool model)
{
    if (!event->local) return false;
    /* Receipts retain the sending identity even if its accepted nick changed
     * while the server was constructing the response. */
    if (event->routed && event->route.direction == SNAG_IRC_OUTGOING)
        return event->route.identity == (model ? SNAG_IRC_AGENT : SNAG_IRC_OPERATOR);
    for (size_t i = 0u; irc && i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        if (snag_irc_endpoint_equal(owner->endpoint, event->endpoint) &&
            strcmp(model ? owner->view.model : owner->view.operator, event->nick) == 0)
            return true;
    }
    return false;
}

static int
open_runtime(struct snag_irc **out, const struct snag_config *config, const char *cwd,
    bool streams_only, snag_irc_event_fn event_fn, snag_irc_trace_fn trace_fn, void *opaque,
    char *error, size_t error_size)
{
    struct snag_irc *irc;
    int rc;

    if (!out || !config || !cwd) return snag_errno(EINVAL);
    *out = NULL;
    irc = calloc(1u, sizeof(*irc));
    if (!irc) return -1;
    rc = pthread_mutex_init(&irc->mutex, NULL);
    if (rc) {
        free(irc);
        errno = rc;
        return -1;
    }
    rc = pthread_cond_init(&irc->changed, NULL);
    if (rc) {
        pthread_mutex_destroy(&irc->mutex);
        free(irc);
        errno = rc;
        return -1;
    }
    irc->event_fn = event_fn;
    irc->trace_fn = trace_fn;
    irc->opaque = opaque;
    irc->streams_only = streams_only;
    irc->wake[0] = irc->wake[1] = SNAG_WAKE_INVALID;
    if (snag_wakeup_create(irc->wake) < 0) goto fail;
    if (snag_irc_core_open(&irc->history, config, cwd, false, NULL, NULL, NULL, error, error_size) <
        0)
        goto fail;
    if (streams_only) {
        *out = irc;
        return 0;
    }
    if (config->irc.listen_explicit &&
        snag_irc_add(irc, config, cwd, true, config->irc.listen, error, error_size) < 0)
        goto fail;
    for (size_t i = 0u; i < config->irc.client_count; ++i) {
        if (snag_irc_add(irc, config, cwd, false, config->irc.clients[i], error, error_size) < 0)
            goto fail;
    }
    *out = irc;
    return 0;
fail:
    snag_irc_close(irc);
    return -1;
}

int
snag_irc_open(struct snag_irc **out, const struct snag_config *config, const char *cwd,
    snag_irc_event_fn event_fn, snag_irc_trace_fn trace_fn, void *opaque, char *error,
    size_t error_size)
{
    return open_runtime(out, config, cwd, false, event_fn, trace_fn, opaque, error, error_size);
}

#ifdef __linux__
int
snag_irc_open_managed(struct snag_irc **out, const struct snag_config *config, const char *cwd,
    snag_irc_event_fn event_fn, snag_irc_trace_fn trace_fn, void *opaque, char *error,
    size_t error_size)
{
    if (!out || !config || !cwd) return snag_errno(EINVAL);
    struct snag_config local = *config;
    local.irc.listen_explicit = false;
    local.irc.client_count = 0u;
    return open_runtime(out, &local, cwd, true, event_fn, trace_fn, opaque, error, error_size);
}
#endif /* __linux__ */

void
snag_irc_close(struct snag_irc *irc)
{
    if (!irc) return;
    stop_owners(irc);
    for (size_t i = 0u; i < irc->owner_count; ++i) free_owner(irc->owners[i]);
    while (irc->count) {
        record_free(irc->records[irc->head]);
        irc->head = (irc->head + 1u) % IRC_RECORDS;
        --irc->count;
    }
    snag_irc_core_close(irc->history);
    snag_wakeup_close(irc->wake);
    pthread_cond_destroy(&irc->changed);
    pthread_mutex_destroy(&irc->mutex);
    free(irc);
}

int
snag_irc_tick(struct snag_irc *irc, int timeout_ms, char *error, size_t error_size)
{
    if (irc && start_owners(irc) == 0 && drain(irc, timeout_ms) == 0) return 0;
    return snag_errorf(error, error_size, "IRC event loop failed: %s", strerror(errno));
}

int
snag_irc_send_route(struct snag_irc *irc, const struct snag_irc_route *route, bool model,
    enum snag_irc_event_kind kind, const char *text, struct snag_buf *report, char *error,
    size_t error_size)
{
    int failed = 0;
    size_t accepted = 0u;
    struct snag_irc_route frozen;

    if (!route || !route->count || route->count > SNAG_IRC_DESTINATIONS_MAX) {
        snag_errorf(error, error_size, "no IRC destination selected; use /names");
        return 1;
    }
    frozen = *route;
    route = &frozen;
    if (kind != SNAG_IRC_TOPIC && kind != SNAG_IRC_MESSAGE && (kind != SNAG_IRC_NOTICE || !model) &&
        kind != SNAG_IRC_NICK)
        return snag_errno(EINVAL);
    for (size_t i = 0u; i < route->count; ++i)
        for (size_t j = 0u; j < i; ++j)
            if (route->targets[i].id == route->targets[j].id) {
                snag_errorf(error, error_size, "duplicate IRC destination");
                return 1;
            }
    if (irc && start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < route->count; ++i) {
        struct irc_owner *owner = NULL;
        struct irc_request request = {
            .kind = kind, .model = model, .text = text, .revision = route->targets[i].revision};
        int rc = 1;
        for (size_t j = 0u; irc && j < irc->owner_count; ++j)
            if (!irc->owners[j]->contact &&
                irc->owners[j]->target.id == route->targets[i].id &&
                irc->owners[j]->target.revision == route->targets[i].revision)
                owner = irc->owners[j];
        if (!owner && irc)
            for (size_t j = 0u; j < irc->owner_count; ++j)
                if (!irc->owners[j]->contact &&
                    irc->owners[j]->target.id == route->targets[i].id &&
                    route->targets[i].revision < irc->owners[j]->target.revision) {
                    /* A number names the endpoint, not one published revision
                     * of it: a stored route gone stale across a reconnect still
                     * reaches the same destination. A claimed future revision
                     * still fails below, keeping the wrong-revision guard. */
                    request.revision = irc->owners[j]->target.revision;
                    owner = irc->owners[j];
                    break;
                }
        if (owner) rc = request_owner(owner, &request);
        if (rc == 0) ++accepted;
        if (rc != 0) {
            failed = 1;
            snag_errorf(error, error_size, "destination %u: %s", route->targets[i].id,
                request.error[0] ? request.error : "unavailable or changed; not performed");
        }
        if (report && snag_buf_printf(report, "destination %u: %s%s\n", route->targets[i].id,
                          rc == 0 ? (owner->view.joined ? "queued" : "queued while connecting")
                                  : "not performed: ",
                          rc == 0            ? ""
                          : request.error[0] ? request.error
                                             : "unavailable or changed") < 0)
            return -1;
        if (irc && irc->failure) return -1;
    }
    return failed ? (accepted ? 2 : 1) : 0;
}

static int
query_open(struct snag_irc *irc, uint32_t destination, enum snag_irc_identity identity,
    const struct snag_irc_query_target *scope, const char *peer,
    struct snag_irc_query_target *target, char *error, size_t error_size)
{
    if (!irc || !target || !peer || (unsigned int)identity > SNAG_IRC_AGENT)
        return snag_errno(EINVAL);
    if (!irc->conversations_bound)
        return snag_fail(error, error_size, ENOTSUP, "session query support is unavailable");
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != destination) continue;
        struct irc_request request = {.query_open = target,
            .text = peer,
            .model = identity == SNAG_IRC_AGENT,
            .query_send = scope};
        int rc = request_owner(owner, &request);
        if (rc == 0)
            target->destination = destination;
        else
            (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC destination is unavailable");
}

int
snag_irc_query_open(struct snag_irc *irc, uint32_t destination, enum snag_irc_identity identity,
    const char *peer, struct snag_irc_query_target *target, char *error, size_t error_size)
{
    return query_open(irc, destination, identity, NULL, peer, target, error, error_size);
}

int
snag_irc_query_open_frozen(struct snag_irc *irc, const struct snag_irc_query_target *scope,
    const char *peer, struct snag_irc_query_target *target, char *error, size_t error_size)
{
    if (!scope) return snag_errno(EINVAL);
    struct snag_irc_query_target frozen = *scope;
    return query_open(
        irc, frozen.destination, frozen.identity, &frozen, peer, target, error, error_size);
}

bool
snag_irc_event_query_target(const struct snag_irc *irc, const struct snag_irc_event *event,
    struct snag_irc_query_target *target)
{
    if (!irc || !event || !event->routed || event->route.kind != SNAG_IRC_QUERY) return false;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        if (!snag_irc_endpoint_equal(irc->owners[i]->endpoint, event->endpoint)) continue;
        *target = (struct snag_irc_query_target){.destination = irc->owners[i]->target.id,
            .identity = event->route.identity,
            .generation = event->route.generation};
        memcpy(target->connection, event->route.connection, sizeof(target->connection));
        memcpy(target->conversation, event->route.conversation, sizeof(target->conversation));
        memcpy(target->peer, event->route.peer, sizeof(target->peer));
        return true;
    }
    return false;
}

int
snag_irc_query_send(struct snag_irc *irc, const struct snag_irc_query_target *target,
    enum snag_irc_event_kind kind, const char *text, bool action, struct snag_buf *report,
    char *error, size_t error_size)
{
    if (!irc || !target || !text) return snag_errno(EINVAL);
    struct snag_irc_query_target frozen = *target;
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != frozen.destination) continue;
        struct irc_request request = {
            .query_send = &frozen, .kind = kind, .text = text, .action = action, .report = report};
        int rc = request_owner(owner, &request);
        if (rc != 0) (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC query destination is unavailable; not sent");
}

int
snag_irc_channel_open(struct snag_irc *irc, const struct snag_irc_query_target *scope,
    const char *room, bool join, struct snag_irc_channel_target *target, char *error,
    size_t error_size)
{
    if (!irc || !scope || !room || !target) return snag_errno(EINVAL);
    struct snag_irc_query_target frozen = *scope;
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != frozen.destination) continue;
        struct irc_request request = {
            .channel_open = target, .query_send = &frozen, .text = room, .channel_join = join};
        int rc = request_owner(owner, &request);
        if (rc == 0)
            target->destination = frozen.destination;
        else
            (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC channel destination is unavailable");
}

int
snag_irc_connection_action(struct snag_irc *irc, const struct snag_irc_query_target *target,
    enum snag_irc_connection_action action, const char *text, struct snag_buf *report, char *error,
    size_t error_size)
{
    if (!irc || !target) return snag_errno(EINVAL);
    struct snag_irc_query_target frozen = *target;
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != frozen.destination) continue;
        struct irc_request request = {.connection_target = &frozen,
            .connection_action = action,
            .text = text,
            .report = report};
        int rc = request_owner(owner, &request);
        if (rc != 0) (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC connection is unavailable");
}

int
snag_irc_channel_action(struct snag_irc *irc, const struct snag_irc_channel_target *target,
    enum snag_irc_channel_action action, const char *text, struct snag_buf *report, char *error,
    size_t error_size)
{
    if (!irc || !target) return snag_errno(EINVAL);
    struct snag_irc_channel_target frozen = *target;
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != frozen.destination) continue;
        struct irc_request request = {
            .channel_target = &frozen, .channel_action = action, .text = text, .report = report};
        int rc = request_owner(owner, &request);
        if (rc != 0) (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC channel destination is unavailable");
}

int
snag_irc_channel_send(struct snag_irc *irc, const struct snag_irc_channel_target *target,
    enum snag_irc_event_kind kind, const char *text, bool action, struct snag_buf *report,
    char *error, size_t error_size)
{
    if (!irc || !target || !text) return snag_errno(EINVAL);
    struct snag_irc_channel_target frozen = *target;
    if (start_owners(irc) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        struct irc_owner *owner = irc->owners[i];
        if (owner->target.id != frozen.destination) continue;
        struct irc_request request = {.channel_target = &frozen,
            .channel_send = true,
            .kind = kind,
            .text = text,
            .action = action,
            .report = report};
        int rc = request_owner(owner, &request);
        if (rc != 0) (void)snag_strcpy(error, error_size, request.error);
        return rc;
    }
    return snag_fail(error, error_size, ESTALE, "IRC channel destination is unavailable; not sent");
}

int
snag_irc_state(const struct snag_irc *irc, struct snag_buf *out, char *error, size_t error_size)
{
    if (!irc || !out) return snag_errno(EINVAL);
    if (snag_buf_printf(out,
            "[IRC room snapshot; @ marks a channel operator]\n"
            "model nick: %s\noperator nick: %s\nhosted: %s\n",
            snag_irc_model_nick(irc), snag_irc_operator_nick(irc),
            host_owner(irc) ? host_owner(irc)->endpoint : "no") < 0)
        goto fail;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];
        int rc = owner->contact
            ? snag_buf_printf(out, "paired channel %s: %s\n", owner->endpoint,
                owner->view.joined ? "joined" : "unavailable")
            : snag_buf_printf(out, "destination[%u]: %s\n", owner->target.id, owner->endpoint);
        if (rc < 0 || snag_buf_append(out, owner->view.text, strlen(owner->view.text)) < 0)
            goto fail;
    }
    if (!irc->owner_count) return snag_buf_printf(out, "no active endpoints\n");
    return 0;
fail:
    return snag_errorf(error, error_size, "IRC snapshot exceeds its bound");
}

int
snag_irc_snapshot(const struct snag_irc *irc, struct snag_buf *out, char *error, size_t error_size)
{
    if (snag_irc_state(irc, out, error, error_size) < 0) return -1;
    return snag_irc_core_history(irc->history, out);
}

int
snag_irc_restore_event(struct snag_irc *irc, const struct snag_irc_event *event)
{
    struct irc_request request = {.event = event};

    if (!irc || snag_irc_core_restore_event(irc->history, event) < 0) return -1;
    for (size_t i = 0u; i < irc->owner_count; ++i)
        if (((irc->owners[i]->hosting && !irc->owners[i]->contact) ||
                snag_irc_endpoint_equal(irc->owners[i]->endpoint, event->endpoint)) &&
            request_owner(irc->owners[i], &request) < 0)
            return -1;
    return 0;
}

const char *
snag_irc_model_nick(const struct snag_irc *irc)
{
    return !irc               ? NULL
           : irc->owner_count ? irc->owners[0]->view.model
                              : snag_irc_core_model_nick(irc->history);
}

const char *
snag_irc_operator_nick(const struct snag_irc *irc)
{
    return !irc               ? NULL
           : irc->owner_count ? irc->owners[0]->view.operator
                              : snag_irc_core_operator_nick(irc->history);
}

bool
snag_irc_identity_changed(struct snag_irc *irc)
{
    bool changed;

    if (!irc) return false;
    pthread_mutex_lock(&irc->mutex);
    changed = irc->identity_changed;
    irc->identity_changed = false;
    pthread_mutex_unlock(&irc->mutex);
    return changed;
}

bool
snag_irc_mentions_agent(const struct snag_irc *irc, const char *endpoint, const char *text)
{
    if (!irc || !endpoint || !text) return false;
    for (size_t i = 0u; i < irc->owner_count; ++i) {
        const struct irc_owner *owner = irc->owners[i];

        if (owner->view.joined &&
            (strcmp(endpoint, "local") == 0 ||
                snag_irc_endpoint_equal(endpoint, owner->endpoint)) &&
            snag_irc_name_mentioned(
                owner->view.casemapping[SNAG_IRC_AGENT], text, owner->view.model))
            return true;
    }
    return false;
}
