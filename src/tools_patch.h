/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_TOOLS_PATCH_H
#define SNAJPAGENT_TOOLS_PATCH_H

#include "turn.h"

#include "snag_jansson.h"
#include <stddef.h>

struct snag_patch_counts {
    unsigned int added, updated, deleted;
};

int snag_tools_patch_targets(const char *patch, const char *workdir,
    struct snag_patch_counts *, json_t *paths);
int snag_tools_apply_patch(const struct snag_response_item *call, const char *session_cwd,
                          json_t **result, char *error, size_t error_size);

#endif
