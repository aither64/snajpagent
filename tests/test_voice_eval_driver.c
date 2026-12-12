/* SPDX-License-Identifier: GPL-2.0-only */
#define main voice_eval_main
#include "../tools/voice_eval_driver.c"
#undef main

#include <assert.h>
#include "audio_device.h"

static void
file_audio(bool backend)
{
    struct snag_audio_device *device = NULL;
    char error[256] = "";
    assert(unsetenv("SNAG_VOICE_EVAL_OWNER") == 0);
    assert(unsetenv("SNAG_VOICE_EVAL_BACKEND") == 0);
    assert(snag_audio_open(true, true, 1u, NULL, NULL, &device, error, sizeof(error)) < 0);
    assert(!device);
#if SNAJPAGENT_AUDIO_DEVICE
    if (backend) assert(!setenv("SNAG_VOICE_EVAL_BACKEND", "1", 1));
    char directory[] = "/tmp/snag-owner-audio-XXXXXX";
    assert(mkdtemp(directory));
    char input[256], output[256], uplink[256];
    snprintf(input, sizeof(input), "%s/input.pcm", directory);
    snprintf(output, sizeof(output), "%s/output.pcm", directory);
    snprintf(uplink, sizeof(uplink), "%s/uplink.pcm", directory);
    FILE *source = fopen(input, "wb");
    assert(source);
    int16_t samples[2400];
    for (size_t i = 0u; i < 2400u; ++i) samples[i] = 300;
    assert(fwrite(samples, sizeof(*samples), 2400u, source) == 2400u);
    assert(!fclose(source));
    assert(!setenv("SNAG_VOICE_EVAL_OWNER", "allow-live", 1));
    assert(!setenv("SNAG_VOICE_EVAL_INPUT", input, 1));
    assert(!setenv("SNAG_VOICE_EVAL_OUTPUT", output, 1));
    assert(!setenv("SNAG_VOICE_EVAL_UPLINK", uplink, 1));
    assert(!snag_audio_open(true, true, 1u, NULL, NULL, &device, error, sizeof(error)));
    uint64_t deadline = snag_monotonic_ms() + 2000u;
    while (snag_audio_mute(device, false) == 1 && snag_monotonic_ms() < deadline) {
        snag_sleep_ms(1u);
    }
    bool captured = false;
    while (!captured && snag_monotonic_ms() < deadline) {
        uint32_t count = snag_audio_capture(device, samples, 2400u, NULL);
        for (size_t i = 0u; i < count; ++i) captured |= samples[i] == 300;
        if (!captured) snag_sleep_ms(1u);
    }
    assert(captured && !snag_audio_fault(device));
    snag_audio_close(device);
    source = fopen(uplink, "rb");
    assert(source && fread(samples, sizeof(*samples), 2400u, source) >= 480u);
    assert(!fclose(source));
    /* A second connection must not overwrite the retained first waveform. */
    assert(snag_audio_open(true, true, 1u, NULL, NULL, &device, error, sizeof(error)) < 0);
    assert(!device);
    assert(!unlink(input) && !unlink(output) && !unlink(uplink) && !rmdir(directory));
    assert(!unsetenv("SNAG_VOICE_EVAL_OWNER"));
    assert(!unsetenv("SNAG_VOICE_EVAL_INPUT"));
    assert(!unsetenv("SNAG_VOICE_EVAL_OUTPUT"));
    assert(!unsetenv("SNAG_VOICE_EVAL_UPLINK"));
    assert(!unsetenv("SNAG_VOICE_EVAL_BACKEND"));
#else
    (void)backend;
#endif /* SNAJPAGENT_AUDIO_DEVICE */
}

static void
evidence_redaction(void)
{
    struct evaluation e = {0};
    e.started = snag_monotonic_ms();
    struct snag_credential credential = {0};
    strcpy(credential.value, "test-secret-never-in-evidence");
    credential.len = strlen(credential.value);
    assert(snag_secret_set_build(&e.secrets, NULL, &credential,
        e.error, sizeof(e.error)) == 0);
    FILE *capture = tmpfile();
    assert(capture);
    int saved = dup(STDOUT_FILENO);
    assert(saved >= 0);
    assert(fflush(stdout) == 0);
    assert(dup2(fileno(capture), STDOUT_FILENO) >= 0);
    assert(emit(&e, "provider", json_pack("{s:{s:s},s:s}", "turn", "transcript",
        "Do not retain test-secret-never-in-evidence here", "message", credential.value)) == 0);
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);
    rewind(capture);
    char bytes[2048] = {0};
    size_t size = fread(bytes, 1u, sizeof(bytes) - 1u, capture);
    assert(size > 0u && !strstr(bytes, credential.value));
    json_t *event = json_loadb(bytes, size, 0u, NULL);
    assert(event && !strcmp(snag_json_string(event, "kind"), "provider"));
    assert(strstr(snag_json_string(json_object_get(json_object_get(event, "data"), "turn"),
        "transcript"), "Do not retain"));
    json_decref(event);
    fclose(capture);
    snag_secret_set_free(&e.secrets);
    snag_credential_clear(&credential);
}

static void
pcm_fixture(void)
{
    FILE *file = tmpfile();
    assert(file);
    const unsigned char bytes[] = {0x34, 0x12, 0xfe, 0xff};
    assert(fwrite(bytes, 1u, sizeof(bytes), file) == sizeof(bytes));
    rewind(file);
    int16_t pcm[480];
    assert(read_pcm(file, pcm) == 0);
    assert(pcm[0] == 0x1234 && pcm[1] == -2 && pcm[2] == 0 && pcm[479] == 0);
    assert(read_pcm(file, pcm) == 0);
    assert(active_samples(pcm, 480u) == 0u);
    fclose(file);

    file = tmpfile();
    assert(file && fputc(1, file) == 1);
    rewind(file);
    assert(read_pcm(file, pcm) < 0);
    fclose(file);
}

static int
cancel_frames(void *opaque, unsigned int wait)
{
    unsigned int *calls = opaque;
    assert(!wait);
    ++*calls;
    return 1;
}

static void
host_startup(void)
{
    struct evaluation e = {0};
    e.started = snag_monotonic_ms();
    struct snag_voice_io io = {send_event, notice, play, interrupt};
    json_t *tools = json_array();
    e.voice = snag_voice_new(&io, &e, "fixture", "asr", "cove", tools);
    json_decref(tools);
    assert(e.voice);
    json_t *session = snag_voice_native_session(e.voice);
    char directory[4096], state[4096];
    const char *tmp = getenv("TMPDIR");
    assert(snprintf(directory, sizeof(directory), "%s/snajpagent-voice-eval-XXXXXX",
        tmp ? tmp : "/tmp") > 0 && mkdtemp(directory));
    assert(snprintf(state, sizeof(state), "%s/state", directory) > 0);
    assert(session && !host_prepare(&e, session, state));
    json_t *items = json_object_get(session, "initial_items");
    assert(json_array_size(items) == 2u);
    const json_t *host = json_array_get(items, 1u);
    assert(!strcmp(snag_json_string(host, "role"), "developer"));
    const char *text = snag_json_string(json_array_get(json_object_get(host, "content"), 0u),
        "text");
    assert(text && strstr(text, "conversation_history") && strstr(text, "Copper Otter"));
    const char *end = strstr(text, "\nHost session context:");
    assert(end);
    json_t *snapshot = json_loadb(text, (size_t)(end - text), JSON_REJECT_DUPLICATES, NULL);
    assert(snapshot && json_is_array(json_object_get(snapshot, "conversation_history")));
    assert(json_is_true(json_object_get(snapshot, "startup_history_complete")));
    assert(e.host.session.active_turn && !e.host.session.pending_queue_count &&
        !e.host.session.pending_steering_count && !e.host.session.usage_totals.responses);
    json_decref(snapshot);
    struct evaluation occupied = {0};
    assert(host_prepare(&occupied, session, state) < 0 && !occupied.host_initialized);
    assert(strstr(occupied.error, "Cannot create fresh synthetic state"));
    assert(!snag_app_voice_fixture_context(&e.host));
    int queued = queue_context(&e);
    if (queued) fprintf(stderr, "Synthetic progress: %s\n", e.error);
    assert(!queued);
    json_t *events = snag_app_voice_fixture_background(&e.host, false);
    assert(events && !json_array_size(events));
    json_decref(events);
    events = snag_app_voice_fixture_background(&e.host, true);
    assert(events && json_array_size(events) == 1u);
    char *wire = json_dumps(events, JSON_COMPACT);
    assert(wire && strstr(wire, "working_context_update") && strstr(wire, "green") &&
        strstr(wire, "battery"));
    free(wire);
    assert(!emit(&e, "host_background_fixture", json_pack("{s:s,s:O}",
        "constructor", "session_owner", "events", events)));
    unsigned int calls = 0u;
    assert(snag_app_voice_fixture_frames(&e.host, NULL, NULL,
        cancel_frames, &calls) < 0 && calls == 1u);
    json_decref(events);
    json_decref(session);
    snag_voice_free(e.voice);
    host_close(&e);
    assert(!e.host_initialized && !e.host_ready);
}

static void
barge_source_order(void)
{
    struct evaluation e = {0};
    e.started = snag_monotonic_ms();
    struct snag_voice_io io = {send_event, notice, play, interrupt};
    json_t *tools = json_array();
    e.voice = snag_voice_new(&io, &e, "fixture", "asr", "cove", tools);
    json_decref(tools);
    assert(e.voice);
    json_decref(snag_voice_native_session(e.voice));
    assert(!snag_voice_begin(e.voice, e.error, sizeof(e.error)));
    int16_t pcm[480];
    for (size_t i = 0u; i < 480u; ++i) pcm[i] = 1200;
    assert(!decoded_output(&e, pcm, 480u, false, 1800u));
    assert(!e.first_audio && e.decoded == 480u && e.played == 480u);
    FILE *input = tmpfile(), *near = tmpfile(), *source = NULL;
    assert(input && near && fputc(1, input) == 1 && fputc(0, input) == 0);
    assert(fputc(2, near) == 2 && fputc(0, near) == 0);
    rewind(input);
    rewind(near);
    assert(!fixture_source(&e, input, near, 1000u, 2000u, &source) && !source);
    assert(!e.input_started && !e.near_started);
    assert(!fixture_source(&e, input, near, 2500u, 3500u, &source) && source == input);
    assert(!read_pcm(source, pcm) && pcm[0] == 1 && feof(input));
    assert(e.input_started && !e.near_started);
    for (size_t i = 0u; i < 480u; ++i) pcm[i] = 1200;
    assert(!decoded_output(&e, pcm, 480u, true, 4000u));
    assert(e.first_audio == 4000u && e.decoded == 960u && e.played == 960u);
    assert(!fixture_source(&e, input, near, 3599u, 4599u, &source) && source == input);
    assert(!fixture_source(&e, input, near, 3600u, 4600u, &source) && source == near);
    assert(!read_pcm(source, pcm) && pcm[0] == 2 && e.near_started);
    fclose(input);
    fclose(near);
    snag_voice_free(e.voice);
}

static json_t *native_feedback;

static int
record_native_feedback(void *opaque, const json_t *event)
{
    (void)opaque;
    assert(!native_feedback);
    native_feedback = json_incref((json_t *)event);
    return 0;
}

static void
native_queue_record(void)
{
    struct evaluation e = {0};
    e.started = snag_monotonic_ms();
    struct snag_voice_io io = {record_native_feedback, notice, play, interrupt};
    json_t *tools = json_array();
    e.voice = snag_voice_new(&io, &e, "fixture", "asr", "cove", tools);
    json_decref(tools);
    assert(e.voice);
    json_decref(snag_voice_native_session(e.voice));
    assert(!snag_voice_begin(e.voice, e.error, sizeof(e.error)));
    json_t *event = json_pack("{s:s,s:{s:s,s:s,s:s}}", "type", "turn.done", "turn",
        "id", "input", "role", "user", "transcript", "Inspect the clock");
    assert(event && !snag_voice_event(e.voice, event, e.error, sizeof(e.error)));
    json_decref(event);
    event = json_pack("{s:s,s:{s:s,s:s,s:s,s:[{s:s,s:s}]}}", "type", "delegation.created",
        "item", "id", "call", "target", "client", "user_bidi_turn_id", "input",
        "content", "type", "input_text", "text", "Inspect the clock");
    assert(event && !snag_voice_event(e.voice, event, e.error, sizeof(e.error)));
    json_decref(event);
    assert(!strcmp(e.call, "call") && snag_voice_result_ready(e.voice));

    /* Capture the local record while the native pending call stays silent. */
    FILE *capture = tmpfile();
    assert(capture && !fflush(stdout));
    int saved = dup(STDOUT_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDOUT_FILENO) >= 0);
    uint64_t before = snag_monotonic_ms();
    uint64_t queued_at = 0u;
    uint64_t admitted_at = snag_monotonic_ms();
    /* Native admission advances the local clock without injecting provider context. */
    assert(!send_queued(&e, &queued_at));
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    assert(!close(saved));
    assert(!native_feedback && snag_voice_result_ready(e.voice));
    assert(queued_at >= admitted_at && queued_at <= snag_monotonic_ms());

    rewind(capture);
    json_t *queued = json_loadf(capture, JSON_REJECT_DUPLICATES, NULL);
    assert(!fclose(capture));
    const char *kind = snag_json_string(queued, "kind");
    uint64_t recorded;
    assert(kind && !strcmp(kind, "queue_ack_sent"));
    assert(!snag_json_integer_u64(queued, "ms", &recorded));
    assert(recorded >= before - e.started && recorded <= queued_at - e.started);
    json_decref(queued);

    const char *result = "Inspection complete.";
    assert(!snag_voice_result(e.voice, e.call, result, e.error, sizeof(e.error)));
    json_t *expected = json_pack("{s:s,s:s,s:s,s:[{s:s,s:s}]}", "type",
        "delegation.context.append", "delegation_item_id", "call", "channel", "speakable",
        "content", "type", "input_text", "text", result);
    assert(expected && json_equal(native_feedback, expected));
    json_decref(expected);
    json_decref(native_feedback);
    native_feedback = NULL;
    snag_voice_free(e.voice);
}

int
main(void)
{
    file_audio(false);
    file_audio(true);
    evidence_redaction();
    pcm_fixture();
    host_startup();
    barge_source_order();
    native_queue_record();
#if SNAJPAGENT_RESIDENT_VOICE
    assert(snag_app_voice_fixture_resident_source() == 0);
    assert(snag_app_voice_fixture_resident_completion() == 0);
    int publication[5];
    for (unsigned int i = 0u; i < 5u; ++i)
        publication[i] = snag_app_voice_fixture_resident_publication(i);
    assert(!publication[0] && !publication[1] && !publication[2] &&
           !publication[3] && !publication[4]);
#endif
    puts("voice eval driver: redaction, PCM, owner framing and cancellation pass");
    return 0;
}
