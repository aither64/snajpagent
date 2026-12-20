/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_JSON_H
#define SNAJPAGENT_JSON_H

#include "base.h"
#include "snag_jansson.h"

/* Owned provider document; wire numbers may include reals. Refresh after mutation. */
struct snag_json_document {
    json_t *value;
    size_t bytes;
    char sha256[SNAG_SHA256_HEX_LEN + 1u];
};

void snag_json_document_free(struct snag_json_document *document);
/* Consumes value; failure leaves an empty document. Initialize with {0}. */
int snag_json_document_set(struct snag_json_document *document, json_t *value, size_t max);
int snag_json_document_measure(struct snag_json_document *document, size_t max);

/* Replace the buffer with canonical JSON; use append below to retain a prefix. */
int snag_json_canonical(const json_t *value, struct snag_buf *out);
/* Replace the buffer. Accepts real numbers; durable canonical JSON does not. */
int snag_json_diagnostic(const json_t *value, struct snag_buf *out);
/* Append compact JSON in insertion order, retaining real types and the buffer bound. */
int snag_json_append(const json_t *value, struct snag_buf *out);
/* Terminal-control payloads retain ASCII-only JSON escaping. */
int snag_json_append_ascii(const json_t *value, struct snag_buf *out);
/* Append a human-readable tree, preserving scalar types and escaped strings. */
int snag_json_inspect(const json_t *value, struct snag_buf *out);
json_t *snag_json_load_strict(
    const unsigned char *data, size_t len, size_t max_len, char *error, size_t error_size);
json_t *snag_json_load_arguments(
    const unsigned char *data, size_t len, size_t max_len, char *error, size_t error_size);
json_t *snag_json_load_canonical_bounded(
    const unsigned char *data, size_t len, size_t max_len, char *error, size_t error_size);
/* Sorted wire JSON permits finite reals; native host canonical values do not. */
int snag_json_wire_digest(const json_t *, size_t, char [SNAG_SHA256_HEX_LEN + 1u], size_t *);
int snag_json_digest(const json_t *value, char out[SNAG_SHA256_HEX_LEN + 1u]);
int snag_json_digest_bounded(
    const json_t *value, size_t max, char out[SNAG_SHA256_HEX_LEN + 1u], size_t *bytes);
/* Fixed field names separated by single spaces; empty means an empty object. */
bool snag_json_exact_keys(const json_t *object, const char *keys);
/* Tool argument diagnostics never echo string values (which may contain secrets). */
bool snag_json_arg_keys(const json_t *, const char *required, const char *optional, char *, size_t);
/* Explicit legacy spelling; both keys, even equal or null, are ambiguous. */
const char *snag_json_arg_name(const json_t *, const char *, const char *, char *, size_t);
bool snag_json_arg_uint(
    const json_t *, const char *, uint64_t, uint64_t, uint64_t, uint64_t *, char *, size_t);
bool snag_json_arg_bool(const json_t *, const char *, bool, bool *, char *, size_t);
bool snag_json_arg_text(
    const json_t *, const char *, size_t, size_t, bool, const char **, char *, size_t);

const char *snag_json_string(const json_t *object, const char *key);
/* Borrow nonempty, bounded UTF-8 without embedded NUL bytes. */
const char *snag_json_bounded_string(const json_t *value, size_t max);
int snag_json_set_new(json_t *object, const char *key, json_t *value);
int snag_json_integer_u64(const json_t *object, const char *key, uint64_t *out);
/* Null is absence (zero); present limits are positive, bounded integers. */
bool snag_json_nullable_limit(const json_t *object, const char *key, uint64_t max, uint64_t *value);
/* Missing/null leaves zero-or-positive value unchanged; conflicting aliases reject. */
int snag_json_merge_limit(const json_t *object, const char *key, uint64_t max, uint64_t *value);
/* Missing or null is unknown; a present value must be a nonnegative integer. */
int snag_json_optional_u64(const json_t *object, const char *key, uint64_t *out, bool *known);

#endif
