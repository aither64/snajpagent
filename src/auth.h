/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_AUTH_H
#define SNAJPAGENT_AUTH_H

#include "config.h"
#include "credential.h"
#include "snag_jansson.h"

typedef int (*snag_auth_pump_fn)(void *, uint32_t);

struct snag_auth_tokens {
    struct snag_credential credential;
    char refresh_token[SNAG_CREDENTIAL_MAX + 1u];
    uint64_t expires_at_ms;
};

/* The invocation owns this descriptor; provider configurations borrow it. */
struct snag_auth_directory {
    int fd;
};

#define SNAG_AUTH_REVISION_MAX 159u
bool snag_auth_revision_valid(const char *);

int snag_auth_directory_open(const char *path, char *error, size_t error_size);
#ifdef __linux__
/* Private enrollment observation consumes the caller's directory at FD 3. */
int snag_auth_enrollment_main(int argc);
/* Sample the exact named ChatGPT login and its native-writer revision from one
 * stable descriptor. A missing/legacy revision leaves ordinary auth usable but
 * returns a nonzero result for managed continuity. */
int snag_auth_sample_revision(int, const struct snag_provider_config *,
    struct snag_auth_tokens *, char [SNAG_AUTH_REVISION_MAX + 1u]);
/* Fresh managed startup only. Use the existing writer lock to initialize a
 * missing revision on the exact selected login, preserving its contents. */
int snag_auth_initialize_revision(const struct snag_provider_config *,
    const struct snag_auth_tokens *, uint64_t deadline, bool (*admitted)(void *), void *,
    char [SNAG_AUTH_REVISION_MAX + 1u]);
#endif
void snag_auth_clear(struct snag_auth_tokens *tokens);
/* Snapshot every provider at owner startup or explicit configuration reload.
 * Missing/invalid inactive logins remain errors until the next snapshot. */
int snag_auth_config_open(int root_fd, const struct snag_auth_directory *directory,
    struct snag_config *config, char *error, size_t error_size);
void snag_auth_config_close(struct snag_config *config);
int snag_auth_config_check(
    const struct snag_provider_config *provider, char *error, size_t error_size);
void snag_auth_json_free(json_t *value);
const char *snag_auth_kind_name(enum snag_auth_kind kind);
int snag_auth_key(struct snag_auth_tokens *tokens, const char *key, char *error, size_t error_size);
/* Offline load uses an attached owner snapshot; otherwise reads the store.
 * Returns 1 for a missing credential, -1 for invalid credentials. */
int snag_auth_load(int root_fd, const struct snag_provider_config *provider,
    struct snag_auth_tokens *tokens, char *error, size_t error_size);
int snag_auth_save(int root_fd, const struct snag_provider_config *provider,
    const struct snag_auth_tokens *tokens, struct snag_auth_tokens *previous,
    snag_auth_pump_fn pump, void *opaque, char *error, size_t error_size);
int snag_auth_restore(int root_fd, const struct snag_provider_config *provider,
    const struct snag_auth_tokens *expected, const struct snag_auth_tokens *previous, char *error,
    size_t error_size);
int snag_auth_logout(int root_fd, const struct snag_provider_config *provider,
    snag_auth_pump_fn pump, void *opaque, char *error, size_t error_size);
/* force only refreshes when the stored access token still equals stale. */
int snag_auth_read(int root_fd, const struct snag_provider_config *provider, bool force,
    const char *stale, struct snag_credential *out, snag_auth_pump_fn pump, void *opaque,
    char *error, size_t error_size);
int snag_auth_access_token(struct snag_auth_tokens *tokens, const char *key, snag_auth_pump_fn pump,
    void *opaque, char *error, size_t error_size);
int snag_auth_device(struct snag_auth_tokens *tokens, snag_auth_pump_fn pump, void *opaque,
    char *error, size_t error_size);
int snag_auth_refresh(struct snag_auth_tokens *tokens, snag_auth_pump_fn pump, void *opaque,
    char *error, size_t error_size);
int snag_auth_device_meta(struct snag_auth_tokens *tokens, snag_auth_pump_fn pump, void *opaque,
    char *error, size_t error_size);
int snag_auth_refresh_meta(struct snag_auth_tokens *tokens, snag_auth_pump_fn pump, void *opaque,
    char *error, size_t error_size);
int snag_auth_token_response_meta(
    json_t *response, struct snag_auth_tokens *tokens, char *error, size_t error_size);

int snag_auth_token_response(
    json_t *response, struct snag_auth_tokens *tokens, char *error, size_t error_size);

#endif
