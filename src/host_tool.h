/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_HOST_TOOL_H
#define SNAJPAGENT_HOST_TOOL_H

#if defined(__linux__) && SNAJPAGENT_VM
#include "json.h"
#include "turn.h"

#include <sys/types.h>

struct app_state;
struct snag_context_control;
struct snag_response_item;
struct snag_host_tool {
    int fd;
    pid_t pid;
    uid_t uid;
    gid_t gid;
    json_t *definition, *schema;
    char name[SNAG_HOST_TOOL_NAME_MAX + 1u];
};

int snag_host_tool_open(struct snag_host_tool *, int, const char *);
int snag_host_context_open(struct snag_host_tool *, int, const char *);
void snag_host_tool_close(struct snag_host_tool *);
bool snag_host_tool_named(const struct snag_host_tool *, const char *);
void snag_host_tool_context(const struct snag_host_tool *, struct snag_context_control *);
int snag_host_tool_run(struct app_state *, const struct snag_response_item *, json_t **);
#endif
#endif
