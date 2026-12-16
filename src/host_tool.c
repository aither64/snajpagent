/* SPDX-License-Identifier: GPL-2.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "host_tool.h"

#if defined(__linux__) && SNAJPAGENT_VM
#include "app_internal.h"
#include "context.h"
#include "fs.h"
#include "json.h"
#include "net.h"
#include "secret_source.h"
#include "tools.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define HOST_DEFINITION_BYTES (32u * 1024u)
#define HOST_CALL_BYTES (128u * 1024u)
#define HOST_RESULT_BYTES 1024u
#define HOST_WAIT_MS 5000u

static void
retire_host_tool(struct snag_host_tool *tool)
{
    if (tool->fd < 0) return;
    (void)shutdown(tool->fd, SHUT_RDWR);
    (void)close(tool->fd);
    tool->fd = -1;
}

void
snag_host_tool_close(struct snag_host_tool *tool)
{
    if (tool->fd >= 0) {
        (void)close(tool->fd);
        tool->fd = -1;
    }
    json_decref(tool->definition);
    json_decref(tool->schema);
    tool->definition = NULL;
    tool->schema = NULL;
}

static bool
host_peer(struct snag_host_tool *tool, int fd)
{
    struct sockaddr_un address;
    socklen_t address_size = sizeof(address);
    int type, passcred;
    socklen_t size = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) < 0 ||
        size != sizeof(type) || type != SOCK_SEQPACKET ||
        getsockname(fd, (struct sockaddr *)&address, &address_size) < 0 ||
        address_size != offsetof(struct sockaddr_un, sun_path) || address.sun_family != AF_UNIX)
        return false;
    address_size = sizeof(address);
    size = sizeof(passcred);
    if (getpeername(fd, (struct sockaddr *)&address, &address_size) < 0 ||
        address_size < offsetof(struct sockaddr_un, sun_path) || address.sun_family != AF_UNIX ||
        getsockopt(fd, SOL_SOCKET, SO_PASSCRED, &passcred, &size) < 0 ||
        size != sizeof(passcred) || passcred != 1)
        return false;
    if (address_size != offsetof(struct sockaddr_un, sun_path)) {
        /* Sending the staged packet with SO_PASSCRED can autobind its sender. */
        char autobind[6] = {0};
        if (address_size != offsetof(struct sockaddr_un, sun_path) + sizeof(autobind) ||
            address.sun_path[0])
            return false;
        memcpy(autobind, address.sun_path + 1u, sizeof(autobind) - 1u);
        if (!snag_hex_is_lower(autobind, sizeof(autobind) - 1u)) return false;
    }
    struct ucred peer;
    size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0 || size != sizeof(peer) ||
        peer.pid <= 0 || peer.uid != geteuid())
        return false;
    tool->pid = peer.pid;
    tool->uid = peer.uid;
    tool->gid = peer.gid;
    return snag_fd_cloexec(fd) == 0;
}

static ssize_t
host_receive(const struct snag_host_tool *tool, char *bytes, size_t limit)
{
    struct iovec payload = {.iov_base = bytes, .iov_len = limit};
    /* Linux puts the socket's mandatory credentials first. A credentials-only
     * buffer leaves no room to install rights, even for the writer lock. */
    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(struct ucred))];
    } control;
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1u,
        .msg_control = control.bytes, .msg_controllen = CMSG_LEN(sizeof(struct ucred))};
    ssize_t count = recvmsg(tool->fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (count < 0) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!count || !header || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_CREDENTIALS ||
        header->cmsg_len != CMSG_LEN(sizeof(struct ucred)) || CMSG_NXTHDR(&message, header))
        return snag_errno(EPROTO);
    struct ucred sender;
    memcpy(&sender, CMSG_DATA(header), sizeof(sender));
    if (sender.pid != tool->pid || sender.uid != tool->uid || sender.gid != tool->gid)
        return snag_errno(EACCES);
    return count;
}

static const char *
host_field(const json_t *record, const char *key, size_t max)
{
    const char *value = snag_json_bounded_string(json_object_get(record, key), max);
    return value && *value ? value : NULL;
}

static json_t *
host_definition(struct snag_host_tool *tool, int fd, const char *digest)
{
    if (!snag_hex_is_lower(digest, SNAG_SHA256_HEX_LEN) || !host_peer(tool, fd)) {
        errno = EINVAL;
        return NULL;
    }
    tool->fd = fd;
    char bytes[HOST_DEFINITION_BYTES];
    ssize_t count = host_receive(tool, bytes, sizeof(bytes));
    if (count <= 0) return NULL;
    char actual[SNAG_SHA256_HEX_LEN + 1u];
    snag_sha256_hex(bytes, (size_t)count, actual);
    json_t *record = !strcmp(actual, digest) ?
        json_loadb(bytes, (size_t)count, JSON_REJECT_DUPLICATES, NULL) : NULL;
    snag_secret_clear(bytes, (size_t)count);
    return record;
}

int
snag_host_context_open(struct snag_host_tool *tool, int fd, const char *digest)
{
    json_t *record = host_definition(tool, fd, digest);
    const char *type = host_field(record, "type", 12u);
    if (!snag_json_exact_keys(record, "v type instructions") ||
        json_integer_value(json_object_get(record, "v")) != 1 ||
        !type || strcmp(type, "host_context") || !host_field(record, "instructions", 16u * 1024u)) {
        json_decref(record);
        return snag_errno(EINVAL);
    }
    tool->definition = record;
    (void)close(tool->fd);
    tool->fd = -1;
    return 0;
}

int
snag_host_tool_open(struct snag_host_tool *tool, int fd, const char *digest)
{
    json_t *record = host_definition(tool, fd, digest);
    json_t *definition = json_object_get(record, "tool");
    const char *type = host_field(record, "type", 9u);
    const char *name = host_field(definition, "name", SNAG_HOST_TOOL_NAME_MAX);
    int rc = -1;
    if (snag_json_exact_keys(record, "v type instructions tool") &&
        json_integer_value(json_object_get(record, "v")) == 1 && type &&
        !strcmp(type, "host_tool") && host_field(record, "instructions", 16u * 1024u) &&
        snag_json_exact_keys(definition, "name description parameters") &&
        snag_host_tool_name_valid(name) && !snag_tool_name_valid(name) &&
        host_field(definition, "description", 4096u) &&
        json_is_object(json_object_get(definition, "parameters"))) {
        char model_name[sizeof(SNAG_HOST_TOOL_PREFIX) + SNAG_HOST_TOOL_NAME_MAX];
        (void)snprintf(model_name, sizeof(model_name), "%s%s", SNAG_HOST_TOOL_PREFIX, name);
        tool->schema = json_copy(definition);
        if (snag_json_set_new(tool->schema, "name", json_string(model_name)) == 0 &&
            snag_json_set_new(tool->schema, "type", json_string("function")) == 0) {
            tool->definition = json_incref(record);
            (void)snag_strcpy(tool->name, sizeof(tool->name), name);
            rc = 0;
        }
    }
    json_decref(record);
    return rc < 0 ? snag_errno(EINVAL) : 0;
}

bool
snag_host_tool_named(const struct snag_host_tool *tool, const char *name)
{
    const char *expected = snag_json_string(tool->schema, "name");
    return expected && name && !strcmp(name, expected);
}

void
snag_host_tool_context(const struct snag_host_tool *tool, struct snag_context_control *context)
{
    const char *instructions = snag_json_string(tool->definition, "instructions");
    const char *type = snag_json_string(tool->definition, "type");
    if (snag_string_in(type, "host_context")) {
        context->developer_instructions = instructions;
        return;
    }
    context->host_instructions = instructions;
    context->host_tool = tool->fd >= 0 ? tool->schema : NULL;
}

static const char *
host_wait(struct app_state *app, struct snag_host_tool *tool, const char *id, uint64_t deadline)
{
    while (snag_monotonic_ms() < deadline) {
        char bytes[HOST_RESULT_BYTES];
        ssize_t count = host_receive(tool, bytes, sizeof(bytes));
        if (count > 0) {
            json_t *reply = json_loadb(bytes, (size_t)count, JSON_REJECT_DUPLICATES, NULL);
            const char *type = host_field(reply, "type", 6u);
            const char *call = host_field(reply, "call_id", SNAG_ID_HEX_LEN);
            const char *status = host_field(reply, "status", 9u);
            const char *result = NULL;
            if (snag_json_exact_keys(reply, "v type call_id status") &&
                json_integer_value(json_object_get(reply, "v")) == 1 && type &&
                !strcmp(type, "result") && call && !strcmp(call, id) && status) {
                if (!strcmp(status, "committed")) result = "committed";
                else if (!strcmp(status, "rejected")) result = "rejected";
                else if (!strcmp(status, "unknown")) result = "unknown";
            }
            json_decref(reply);
            return result;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
        if (snag_app_active_input_pump(app, 0u)) break;
        uint64_t now = snag_monotonic_ms();
        if (now >= deadline) break;
        int remaining = (int)(deadline - now);
        snag_socket_event fds[] = {{tool->fd, SNAG_NET_READ, 0},
            {snag_ui_wake_fd(&app->ui), SNAG_NET_READ, 0}};
        if (snag_socket_poll(fds, 2u, remaining < 25 ? remaining : 25) < 0 && errno != EINTR)
            break;
    }
    return NULL;
}

int
snag_host_tool_run(struct app_state *app, const struct snag_response_item *call, json_t **result)
{
    struct snag_host_tool *tool = app->host_tool;
    const char *status = "unavailable";
    if (tool->fd >= 0 && !app->session.active_read_only && app->session.active_turn &&
        !app->managed_initial_sha256 && !app->automatic_work_held && !app->shutdown_prepared &&
        !snag_ui_leaving(&app->ui) && call->kind == SNAG_ITEM_TOOL_CALL &&
        snag_hex_is_lower(call->call_id, SNAG_ID_HEX_LEN) && json_is_object(call->arguments)) {
        uint64_t deadline = snag_monotonic_ms() + HOST_WAIT_MS;
        struct snag_buf bytes = {.max = HOST_CALL_BYTES};
        json_t *request = json_pack("{s:i,s:s,s:s,s:s,s:s,s:s,s:s,s:O}", "v", 1, "type", "call",
            "session", app->session.id, "instance", app->ui.view_instance,
            "turn", app->session.active_turn_id, "call_id", call->call_id, "name", tool->name,
            "arguments", call->arguments);
        if (request && snag_json_canonical(request, &bytes) == 0 &&
            snag_monotonic_ms() < deadline) {
            snag_socket_event fd = {.fd = tool->fd, .events = SNAG_NET_READ};
            ssize_t sent = snag_socket_poll(&fd, 1u, 0) == 0 ?
                send(tool->fd, bytes.data, bytes.len, MSG_DONTWAIT | MSG_NOSIGNAL) : -1;
            if (sent == (ssize_t)bytes.len) {
                status = host_wait(app, tool, call->call_id, deadline);
                if (!status) {
                    retire_host_tool(tool);
                    status = "unknown";
                }
            } else {
                retire_host_tool(tool);
            }
        }
        json_decref(request);
        snag_secret_clear(bytes.data, bytes.len);
        snag_buf_free(&bytes);
    }
    *result = snag_tool_result_terminal(!strcmp(status, "committed"), status);
    return *result ? 0 : -1;
}
#endif
