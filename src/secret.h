/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_SECRET_H
#define SNAJPAGENT_SECRET_H

#include "config.h"
#include "credential.h"
#include "wire.h"
#include "snag_jansson.h"

struct snag_secret_set {
    const char **values;
    size_t capacity, retained_bytes, retained_limit;
    struct snag_wire_secrets wire;
    bool checked_config, unresolved_sources;
};

/* Apply a private aggregate allocation limit. Zero keeps ordinary historical
 * behavior; set the limit before retaining any values. */
int snag_secret_set_limit(struct snag_secret_set *set, size_t limit);
/* Zero-initialize once; subsequent builds retain old values through rotation. */
int snag_secret_set_build(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, char *error, size_t error_size);
int snag_secret_set_build_until(struct snag_secret_set *set, const struct snag_config *config,
    const struct snag_credential *credential, uint64_t deadline, char *error, size_t error_size);
int snag_secret_set_build_retained_until(struct snag_secret_set *set,
    const struct snag_config *config, const struct snag_credential *credential, uint64_t deadline,
    char *error, size_t error_size);
int snag_secret_set_merge(struct snag_secret_set *set, const struct snag_secret_set *source,
    char *error, size_t error_size);
int snag_secret_set_merge_until(struct snag_secret_set *set,
    const struct snag_secret_set *source, uint64_t deadline, char *error, size_t error_size);
/* The caller validates the annotation shape and owns the admission lease. */
int snag_secret_set_retain_literals(struct snag_secret_set *, const json_t *, uint64_t deadline);
void snag_secret_set_free(struct snag_secret_set *set);
int snag_secret_result(
    const struct snag_secret_set *set, json_t *result, char *error, size_t error_size);

#endif
