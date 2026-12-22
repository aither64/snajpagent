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
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define HOST_DEFINITION_BYTES (32u * 1024u)
#define HOST_CALL_BYTES (128u * 1024u)
#define HOST_RESULT_BYTES (128u * 1024u)
#define HOST_WAIT_MS 5000u
#define HOST_V2_WAIT_MS 130000u
#define HOST_FIRST_FD 7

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
snag_host_tool_open(struct snag_host_tool *tool, int fd, const char *digest, int version)
{
    json_t *record = host_definition(tool, fd, digest);
    json_t *definition = json_object_get(record, "tool");
    const char *type = host_field(record, "type", 9u);
    const char *name = host_field(definition, "name", SNAG_HOST_TOOL_NAME_MAX);
    int rc = -1;
    const char *keys = version == 1 ? "v type instructions tool" : "v type tool";
    json_t *parameters = json_object_get(definition, "parameters");
    const char *schema_type = host_field(parameters, "type", 6u);
    if (snag_json_exact_keys(record, keys) &&
        json_integer_value(json_object_get(record, "v")) == version && type &&
        !strcmp(type, "host_tool") &&
        (version == 1 ? host_field(record, "instructions", 16u * 1024u) != NULL :
                        schema_type && !strcmp(schema_type, "object")) &&
        snag_json_exact_keys(definition, "name description parameters") &&
        snag_host_tool_name_valid(name) && !snag_tool_name_valid(name) &&
        strncmp(name, SNAG_HOST_TOOL_PREFIX, sizeof(SNAG_HOST_TOOL_PREFIX) - 1u) &&
        host_field(definition, "description", 4096u) && json_is_object(parameters)) {
        char model_name[sizeof(SNAG_HOST_TOOL_PREFIX) + SNAG_HOST_TOOL_NAME_MAX];
        (void)snprintf(model_name, sizeof(model_name), "%s%s", SNAG_HOST_TOOL_PREFIX, name);
        tool->schema = json_copy(definition);
        if (snag_json_set_new(tool->schema, "name", json_string(model_name)) == 0 &&
            snag_json_set_new(tool->schema, "type", json_string("function")) == 0 &&
            (version == 1 || snag_json_set_new(tool->schema, "strict", json_false()) == 0)) {
            tool->version = version;
            tool->definition = json_incref(record);
            (void)snag_strcpy(tool->name, sizeof(tool->name), name);
            rc = 0;
        }
    }
    json_decref(record);
    return rc < 0 ? snag_errno(EINVAL) : 0;
}

void
snag_host_tools_close(struct snag_host_tools *tools)
{
    for (size_t i = 0; i < tools->count; ++i) snag_host_tool_close(&tools->items[i]);
    free(tools->items);
    *tools = (struct snag_host_tools){0};
}

int
snag_host_tools_open(struct snag_host_tools *tools, const struct snag_host_tool *legacy,
    char **args, size_t count)
{
    if (!count) return 0;
    tools->items = calloc(count, sizeof(*tools->items));
    if (!tools->items) return -1;
    tools->count = count;
    for (size_t i = 0; i < count; ++i) tools->items[i].fd = HOST_FIRST_FD + (int)i;
    for (size_t i = 0; i < count; ++i) {
        struct snag_host_tool *tool = &tools->items[i];
        struct stat current, other;
        if (fstat(tool->fd, &current) < 0) return -1;
        for (int fd = 3; fd < tool->fd; ++fd) {
            if (fstat(fd, &other) == 0 && current.st_dev == other.st_dev &&
                current.st_ino == other.st_ino)
                return snag_errno(EINVAL);
        }
        if (snag_host_tool_open(tool, tool->fd, args[2u * i + 1u], 2) < 0 ||
            !strcmp(tool->name, legacy->name))
            return snag_errno(EINVAL);
        for (size_t j = 0; j < i; ++j) {
            if (!strcmp(tool->name, tools->items[j].name)) return snag_errno(EINVAL);
        }
    }
    return 0;
}

static bool
host_named(const struct snag_host_tool *tool, const char *name)
{
    const char *expected = snag_json_string(tool->schema, "name");
    return expected && name && !strcmp(name, expected);
}

struct snag_host_tool *
snag_host_tool_find(const struct app_state *app, const char *name)
{
    if (app->host_tool && host_named(app->host_tool, name)) return app->host_tool;
    if (app->host_tools) {
        for (size_t i = 0; i < app->host_tools->count; ++i) {
            struct snag_host_tool *tool = &app->host_tools->items[i];
            if (host_named(tool, name)) return tool;
        }
    }
    return NULL;
}

void
snag_host_tool_context(const struct app_state *app, struct snag_context_control *context,
    bool compact)
{
    context->host_tools = app->host_tools;
    const struct snag_host_tool *tool = app->host_tool;
    if (!tool || (compact && !app->managed_irc_v2)) return;
    const char *instructions = snag_json_string(tool->definition, "instructions");
    const char *type = snag_json_string(tool->definition, "type");
    if (snag_string_in(type, "host_context")) {
        context->developer_instructions = instructions;
        return;
    }
    context->host_instructions = instructions;
    context->host_tool = tool->fd >= 0 ? tool->schema : NULL;
}

static json_t *
host_result(const json_t *reply, const char *status)
{
    json_t *output = json_object_get(reply, "output");
    const char *text = host_field(reply, "output", HOST_RESULT_BYTES);
    if (!strcmp(status, "committed")) {
        if (text) return snag_tool_result_terminal(true, text);
        if (!json_is_object(output)) return NULL;
        char *encoded = json_dumps(output, JSON_COMPACT);
        json_t *result = encoded ? snag_tool_result_terminal(true, encoded) : NULL;
        free(encoded);
        return result;
    }
    if (!text) return NULL;
    json_t *message = json_sprintf("%s: %s", status, text);
    json_t *result = message ? snag_tool_result_terminal(false, json_string_value(message)) : NULL;
    json_decref(message);
    return result;
}

static const char *
host_wait(struct app_state *app, struct snag_host_tool *tool, const char *id, uint64_t deadline,
    json_t **output)
{
    bool v2 = tool->version == 2;
    while (snag_monotonic_ms() < deadline) {
        char bytes[HOST_RESULT_BYTES];
        ssize_t count = host_receive(tool, bytes, v2 ? sizeof(bytes) : 1024u);
        if (count > 0) {
            json_t *reply = json_loadb(bytes, (size_t)count, JSON_REJECT_DUPLICATES, NULL);
            const char *type = host_field(reply, "type", 6u);
            const char *call = host_field(reply, "call_id", SNAG_ID_HEX_LEN);
            const char *status = host_field(reply, "status", 9u);
            const char *result = NULL;
            const char *keys = v2 ? "v type call_id status output" :
                                    "v type call_id status";
            if (snag_json_exact_keys(reply, keys) &&
                json_integer_value(json_object_get(reply, "v")) == tool->version && type &&
                !strcmp(type, "result") && call && !strcmp(call, id) && status) {
                if (!strcmp(status, "committed")) result = "committed";
                else if (!strcmp(status, "rejected")) result = "rejected";
                else if (!strcmp(status, "unknown")) result = "unknown";
            }
            if (v2 && result) {
                *output = host_result(reply, result);
                if (!*output) result = NULL;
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
snag_host_tool_run(struct app_state *app, struct snag_host_tool *tool,
    const struct snag_response_item *call, json_t **result)
{
    *result = NULL;
    const char *status = tool->version == 2 ? "not submitted" : "unavailable";
    if (tool->fd >= 0 && !app->session.active_read_only && app->session.active_turn &&
        !app->managed_initial_sha256 && !app->automatic_work_held && !app->shutdown_prepared &&
        !app->goal_budget_wrapup && !snag_app_context_cancelled(app) &&
        call->kind == SNAG_ITEM_TOOL_CALL &&
        snag_hex_is_lower(call->call_id, SNAG_ID_HEX_LEN) && json_is_object(call->arguments)) {
        uint64_t wait = tool->version == 2 ? HOST_V2_WAIT_MS : HOST_WAIT_MS;
        uint64_t deadline = snag_monotonic_ms() + wait;
        struct snag_buf bytes = {.max = HOST_CALL_BYTES};
        json_t *request = json_pack("{s:i,s:s,s:s,s:s,s:s,s:s,s:s,s:O}",
            "v", tool->version, "type", "call",
            "session", app->session.id, "instance", app->ui.view_instance,
            "turn", app->session.active_turn_id, "call_id", call->call_id, "name", tool->name,
            "arguments", call->arguments);
        if (request && snag_json_canonical(request, &bytes) == 0 &&
            snag_monotonic_ms() < deadline) {
            snag_socket_event fd = {.fd = tool->fd, .events = SNAG_NET_READ};
            ssize_t sent = snag_socket_poll(&fd, 1u, 0) == 0 ?
                send(tool->fd, bytes.data, bytes.len, MSG_DONTWAIT | MSG_NOSIGNAL) : -1;
            if (sent == (ssize_t)bytes.len) {
                status = host_wait(app, tool, call->call_id, deadline, result);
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
    if (!*result) *result = snag_tool_result_terminal(!strcmp(status, "committed"), status);
    return *result ? 0 : -1;
}
#endif
