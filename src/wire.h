/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_WIRE_H
#define SNAJPAGENT_WIRE_H

#include "base.h"
#include "snag_jansson.h"

#include <stddef.h>

#define SNAG_WIRE_BODY_MAX (2u * 1024u * 1024u)
#define SNAG_WIRE_HEADER_MAX (16u * 1024u)
#define SNAG_WIRE_SECRET_MAX 16384u

struct snag_wire_secrets {
    const char *const *values;
    size_t count;
};

/* Length of the longest secret matching the supplied byte prefix, or zero. */
size_t snag_wire_secret_match(
    const unsigned char *data, size_t len, const struct snag_wire_secrets *secrets);
/* A partial range also protects matching secret suffixes at its beginning and
 * prefixes at its unfinished end, until adjacent bytes disambiguate them. */
size_t snag_wire_secret_span(const unsigned char *, size_t, bool partial_begin, bool partial_end,
    const struct snag_wire_secrets *);
int snag_wire_json_redact_bounded(const unsigned char *data, size_t len, size_t input_max,
    const struct snag_wire_secrets *secrets, struct snag_buf *out, char *error, size_t error_size);
/* Mutates an exclusively owned tree within a compact JSON byte bound.
 * On failure discard the partially redacted value. */
int snag_wire_value_redact(json_t **value, const struct snag_wire_secrets *, size_t max,
    char *error, size_t error_size);
int snag_wire_json_redact(const unsigned char *data, size_t len,
    const struct snag_wire_secrets *secrets, struct snag_buf *out, char *error, size_t error_size);
int snag_wire_header_redact(const unsigned char *line, size_t len,
    const struct snag_wire_secrets *secrets, struct snag_buf *out);

#endif
