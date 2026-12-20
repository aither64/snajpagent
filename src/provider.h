/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_PROVIDER_H
#define SNAJPAGENT_PROVIDER_H

#include "config.h"
#include "credential.h"
#include "http.h"
#include "responses.h"
#include "turn.h"

#include "snag_jansson.h"
#include <stddef.h>

struct snag_ui;
struct snag_secret_set;

typedef int (*snag_provider_pump_fn)(void *opaque, unsigned int timeout_ms);
/* Called once after a response.created event has been validated. */
typedef int (*snag_provider_ready_fn)(void *opaque);
/* Retained response bytes after a validated SSE record, with pump_opaque. */
typedef int (*snag_provider_progress_fn)(void *opaque, size_t output_bytes);

/* Pump: -1 failure, 0 continue, 1 steer, 2 cancel, 3 new non-steering input.
 * New input lets a healthy response finish but prevents further retries. */
#define SNAG_PROVIDER_NEW_INPUT 3

/* Optional native operation is absent; no semantic output was returned. */
#define SNAG_PROVIDER_UNSUPPORTED 4
/* Typed context overflow from a count or native compaction operation. */
#define SNAG_PROVIDER_CONTEXT_OVERFLOW 5
/* The provider answered with an error status: the request reached it and was
 * rejected, so shrinking the source would only re-send the same call. */
#define SNAG_PROVIDER_REJECTED 6

/* Native compaction was rate limited without producing a checkpoint. Keep this
 * an error for ordinary callers; oversized turns may recover from durable history. */
#define SNAG_PROVIDER_COMPACT_BUSY (-2)

/* A native summary exhausted its request deadline without a provider error.
 * Its caller may fit a smaller source; this is not evidence of token overflow. */
#define SNAG_PROVIDER_COMPACT_TIMEOUT (-3)
/* Preparation failures retain the pending route during paced recovery. */
#define SNAG_PROVIDER_USAGE_LIMIT (-4)
#define SNAG_PROVIDER_OVERLOADED (-5)
#define SNAG_PROVIDER_POLICY_STOP (-6)
int snag_provider_prepare_failure(const struct snag_provider_failure *, long, int, bool);
bool snag_provider_preflight_handled(int rc);

/* One synchronous caller owns this connection cache; nested requests use their
 * own transport while it is busy. Close after the owner's requests have joined. */
struct snag_provider_transport {
    CURLM *multi;
    bool busy;
    /* A mixed subscription owner binds all reused response requests to the
     * launch account and withholds provider-authored diagnostics. */
    const char *expected_account;
    bool private_mixed_diagnostics;
    bool (*subscription_current)(void *, const struct snag_credential *);
    void *subscription_owner;
};
void snag_provider_transport_close(struct snag_provider_transport *);
/* Guarded repeats require a final pre-dispatch veto from libcurl. */
bool snag_provider_dispatch_guard_available(void);

/* Borrowed during synchronous setup. Request state is captured before pumping;
 * refreshed credentials remain private to the request. */
struct snag_provider_connection {
    const struct snag_config *config;
    const struct snag_provider_config *provider;
    const struct snag_credential *credential;
    struct snag_ui *render;
    snag_provider_pump_fn pump;
    void *pump_opaque;
    /* Stable per-conversation identity, sent to the proxy as its cache-affinity key; NULL omits
     * it. */
    const char *session_id;
    /* A request that legitimately runs long without sending a byte (a compaction
     * summary) is bounded by the provider request timeout, not the idle timeout.
     * Zero keeps the idle timeout. */
    uint32_t low_speed_override_ms;
    /* Consulted at retry boundaries with pump_opaque; NULL uses config. */
    bool (*retry_allowed)(const void *opaque);
    snag_provider_progress_fn progress;
    /* Optional frozen secrets, borrowed for this call and merged before filtering. */
    const struct snag_secret_set *protection;
    struct snag_provider_transport *transport;
};

enum snag_audio_operation { SNAG_AUDIO_LISTEN, SNAG_AUDIO_TRANSCRIBE, SNAG_AUDIO_SPEAK };
/* Resolve optional audio preferences against the selected coding provider. */
const struct snag_provider_config *snag_provider_audio_config(
    const struct snag_config *, const char *selected, struct snag_audio_config *);
bool snag_provider_native_audio(const struct snag_provider_config *);
/* One paid request only: no automatic retry, body diagnostics or coding history.
 * Listen takes {model,question} metadata and streams WAV as base64. Both input
 * operations borrow WAV bytes for the duration of the call. Output rolls
 * back on failure. Native subscription transcription uses its own endpoint. */
int snag_provider_audio(enum snag_audio_operation operation, const json_t *request,
    const struct snag_buf *wav, const struct snag_config *config,
    const struct snag_provider_config *provider, const struct snag_credential *credential,
    snag_provider_pump_fn pump, void *opaque, struct snag_buf *output, char *error,
    size_t error_size);

/* A known transport failure ended the attempt. The owner may replace the
 * connection, but must discard its pending media and partial writes. */
#define SNAG_PROVIDER_VOICE_RETRY (-2)

/* One owner, one realtime WSS connection. No device, journal, retry or coding
 * executor here. Caller owns message buffers and retries only unsent bytes.
 * receive: 1 whole text message, 0 incomplete/would-block, -1 stopped/error,
 * SNAG_PROVIDER_VOICE_RETRY for a known recoverable transport failure.
 * Call/open/attach/send also preserve this typed failure for the owner.
 * Clear the receive buffer after each whole message; preserve it otherwise. */
struct snag_voice_socket;
/* Resolve/refresh once before starting voice. Call and attach use the supplied
 * credential snapshot; neither resolves the provider's secret source again.
 * Optional call failure contains complete, validated HTTP rejection facts;
 * its message passes through the transport's credential filter. */
int snag_provider_voice_call(const struct snag_provider_connection *, const char *sdp,
    const json_t *session, struct snag_buf *answer, char call[257], struct snag_provider_failure *,
    char *, size_t);
int snag_provider_voice_attach(const struct snag_provider_config *, const struct snag_credential *,
    const char *call, snag_provider_pump_fn, void *, struct snag_voice_socket **, char *, size_t);
int snag_provider_voice_open(const struct snag_provider_config *, const struct snag_credential *,
    const char *model, snag_provider_pump_fn, void *, struct snag_voice_socket **, char *, size_t);
int snag_provider_voice_send(
    struct snag_voice_socket *, const void *, size_t, size_t *, char *, size_t);
int snag_provider_voice_receive(struct snag_voice_socket *, struct snag_buf *, char *, size_t);
int snag_provider_voice_wait(struct snag_voice_socket *, bool writing, unsigned int timeout);
void snag_provider_voice_close(struct snag_voice_socket *);
/* A validated session.closed ended native application traffic. Cleanup still
 * closes the WebSocket, without sending session.close a second time. */
void snag_provider_voice_finish(struct snag_voice_socket *);
struct snag_voice_finalization {
    /* Local transport acceptance, distinct from the validated remote event. */
    bool close_sent;
    json_t *event;
};
/* Stop media before calling. Only a validated session.closed confirms the
 * remote application end; unrelated late content is discarded. Returns 1 with
 * an owned event, 0 when unnecessary, or -1 when unconfirmed. Always close the
 * transport afterwards. Supply the owner's in-progress receive buffer and
 * bounded cleanup budget; an interrupted frame must retain its prefix. */
int snag_provider_voice_finalize(struct snag_voice_socket *, struct snag_buf *, uint32_t,
    struct snag_voice_finalization *, char *, size_t);

/* Fixed-issuer auth transport: bounded, cancellable, and never body-logged. */
int snag_provider_auth_get(const char *issuer, const char *path,
    const struct snag_credential *credential, json_t **response, long *status,
    snag_provider_pump_fn pump, void *opaque, char *error, size_t error_size);
int snag_provider_auth_post(const char *issuer, const char *path, const char *type,
    const void *body, size_t size, json_t **response, long *status, snag_provider_pump_fn pump,
    void *opaque, char *error, size_t error_size);

/* Responses operations return 1 for steering or 2 for cancellation. */
int snag_provider_responses_count(const struct snag_provider_connection *connection,
    const json_t *request, uint64_t *input_tokens, bool *endpoint_unsupported, char *error,
    size_t error_size, unsigned int *retry_count);

int snag_provider_responses_compact(const struct snag_provider_connection *connection,
    const json_t *request, struct snag_json_document *output, char *error, size_t error_size,
    unsigned int *retry_count);

int snag_provider_responses_compact_observed(const struct snag_provider_connection *connection,
    const json_t *request, struct snag_json_document *output, struct snag_secret_set *protection,
    char *error, size_t error_size, unsigned int *retry_count);

/* Probe native compaction after login: 1 supported, 0 absent on the API route,
 * -1 inconclusive. Codex requires a completed encrypted compaction result. */
int snag_provider_native_compaction_probe(const struct snag_provider_connection *connection,
    const char *model, char *error, size_t error_size);

/* Optional protection receives the transport's owned secret snapshot, including
 * refreshed credentials. Initialize it to zero; a call replaces prior contents.
 * Public consumers retain it before releasing output; private graphs stay intact. */
int snag_provider_responses_create(const struct snag_provider_connection *connection,
    const json_t *request, snag_responses_emit_fn emit, void *emit_opaque,
    snag_responses_hosted_fn hosted, void *hosted_opaque, snag_provider_ready_fn ready,
    void *ready_opaque, struct snag_response_graph *graph, struct snag_provider_failure *failure,
    struct snag_secret_set *protection, char *error, size_t error_size, unsigned int *retry_count);

enum snag_provider_preview_event {
    SNAG_PROVIDER_PREVIEW_BIND,
    SNAG_PROVIDER_PREVIEW_FRAME_BEGIN,
    SNAG_PROVIDER_PREVIEW_FRAME_END,
    SNAG_PROVIDER_PREVIEW_UNBIND
};

/* A private synchronous observer. BIND borrows the first attempt's decoder
 * and literal set until UNBIND. No preview decision changes the request. */
typedef void (*snag_provider_preview_fn)(void *, enum snag_provider_preview_event,
    const struct snag_responses_stream *, const struct snag_secret_set *);

int snag_provider_responses_create_observed(const struct snag_provider_connection *connection,
    const json_t *request, snag_responses_emit_fn emit, void *emit_opaque,
    snag_responses_hosted_fn hosted, void *hosted_opaque, snag_provider_ready_fn ready,
    void *ready_opaque, struct snag_response_graph *graph, struct snag_provider_failure *failure,
    struct snag_secret_set *protection, snag_provider_preview_fn preview,
    bool (*reconnect_current)(const void *), bool repeated_rejection, char *error,
    size_t error_size, unsigned int *retry_count);

int snag_provider_models_list(const struct snag_provider_connection *connection, json_t **models,
    char *error, size_t error_size);

/* Authenticate fresh capability evidence for this account, model and effort.
 * The returned spelling is static. A positive result is a pump interruption. */
int snag_provider_daybreak_program(const struct snag_provider_connection *connection,
    const char *model, const char *effort, struct snag_secret_set *protection,
    const char **program, char *error, size_t error_size);
int snag_provider_subscription_selection(const struct snag_provider_connection *,
    const char *model, const char *effort, bool require_daybreak, struct snag_secret_set *,
    const char **program, char *error, size_t error_size);

int snag_provider_native_compaction_protocol(const struct snag_provider_connection *connection,
    const char *model, bool *responses_v2, char *error, size_t error_size);

const char *snag_provider_catalog_protocol(const struct snag_provider_config *provider);

#endif
