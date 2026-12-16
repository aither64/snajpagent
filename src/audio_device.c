/* SPDX-License-Identifier: GPL-2.0-only */
#include "audio_device.h"
#include "fs.h"
#include "pcm.h"
#include "secret_source.h"
#include <stdlib.h>
#include <string.h>

#if SNAJPAGENT_AUDIO_DEVICE
#include <speex/speex_echo.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include "audio_record.inc"

/* Budget 20 ms frames and a 250 ms filter tail for device delay and reflections. */
#define SNAG_ECHO_FRAMES 480u
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_NULL
#include <miniaudio.h>

struct snag_audio_device {
    ma_context context;
    ma_device device;
    struct snag_pcm input, output;
    struct snag_pcm_playout playout;
    int16_t *input_samples, *output_samples;
    atomic_uint mute, silenced, fault, delivered;
    atomic_flag playback_gate;
    bool playback_paused; /* Protected by playback_gate, including callback reads. */
    atomic_flag clock_gate;
    uint32_t clock_frames;
    atomic_uint_fast64_t capture_base, echo_until;
    atomic_bool debug;
    _Atomic(struct audio_recording *) recording;
    atomic_uint_fast64_t callbacks, callback_ms, capture_frames;
    atomic_uint_fast64_t raw_energy, filtered_energy, reference_energy;
    uint64_t capture_clock;
    uint64_t capture_read;
    bool capturing;
    unsigned int channels;
    SpeexEchoState *echo;
    uint32_t echo_frames;
    int16_t echo_capture[2][SNAG_ECHO_FRAMES];
    int16_t echo_filtered[2][SNAG_ECHO_FRAMES];
    unsigned int echo_capture_slot;
    int16_t echo_render[2u * SNAG_ECHO_FRAMES];
    bool context_ready, device_ready, capture, playback;
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
    void (*interrupt_hook)(void *);
    void *interrupt_opaque;
#endif
};

bool
snag_audio_capture_clock(struct snag_audio_device *owner, uint32_t *position, uint64_t *at_ms)
{
    if (!owner->capture || atomic_flag_test_and_set_explicit(&owner->clock_gate,
                               memory_order_acquire))
        return false;
    uint64_t when = atomic_load_explicit(&owner->callback_ms, memory_order_relaxed);
    if (when) {
        *position = owner->clock_frames;
        *at_ms = when;
    }
    atomic_flag_clear_explicit(&owner->clock_gate, memory_order_release);
    return when != 0u;
}

static void
reference_activity(struct snag_audio_device *owner, const int16_t *samples, uint32_t count,
    uint64_t through)
{
    uint64_t energy = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        int64_t sample = samples[i];
        energy += (uint64_t)(sample * sample);
    }
    /* Codec silence is quiet. Protect the existing 250 ms echo tail only
     * after an actually rendered reference. */
    if (count && energy / count >= 32u * 32u)
        atomic_store_explicit(&owner->echo_until, through + 6000u, memory_order_release);
}

static int
capture_pcm(
    struct snag_audio_device *owner, const int16_t *input, const int16_t *output, uint32_t frames)
{
    if (!owner->echo) {
        return frames <= 48000u - snag_pcm_available(&owner->input) &&
                       snag_pcm_write(&owner->input, input, frames) == frames
                   ? 0
                   : -1;
    }
    if (!output) return -1;
    uint64_t position = owner->capture_clock - frames - owner->echo_frames;
    while (frames) {
        int16_t *capture = owner->echo_capture[owner->echo_capture_slot];
        uint32_t count = SNAG_ECHO_FRAMES - owner->echo_frames;
        if (count > frames) count = frames;
        memcpy(capture + owner->echo_frames, input, count * sizeof(*input));
        memcpy(owner->echo_render + owner->echo_frames * owner->channels, output,
            count * owner->channels * sizeof(*output));
        owner->echo_frames += count;
        input += count;
        output += count * owner->channels;
        frames -= count;
        if (owner->echo_frames == SNAG_ECHO_FRAMES) {
            int16_t *filtered = owner->echo_filtered[owner->echo_capture_slot];
            owner->echo_frames = 0u;
            speex_echo_cancellation(owner->echo, capture, owner->echo_render, filtered);
            /* Keep one frame of delay for both raw and cancelled microphone
             * input. Neither selection needs nonlinear speech attenuation. */
            uint64_t delayed = position >= SNAG_ECHO_FRAMES ? position - SNAG_ECHO_FRAMES : 0u;
            const int16_t *captured = delayed <
                atomic_load_explicit(&owner->echo_until, memory_order_relaxed)
                ? owner->echo_filtered[owner->echo_capture_slot ^ 1u]
                : owner->echo_capture[owner->echo_capture_slot ^ 1u];
            /* This reference belongs after the delayed microphone frame.
             * Later playback in a large callback cannot affect earlier input. */
            reference_activity(owner, owner->echo_render, SNAG_ECHO_FRAMES * owner->channels,
                position + SNAG_ECHO_FRAMES);
            position += SNAG_ECHO_FRAMES;
            if (atomic_load_explicit(&owner->debug, memory_order_relaxed)) {
                uint64_t raw = 0u, clean = 0u, reference = 0u;
                for (size_t i = 0u; i < SNAG_ECHO_FRAMES; ++i) {
                    int64_t a = capture[i], b = captured[i];
                    int64_t c = owner->echo_render[i * owner->channels];
                    raw += (uint64_t)(a * a);
                    clean += (uint64_t)(b * b);
                    reference += (uint64_t)(c * c);
                }
                atomic_fetch_add_explicit(&owner->capture_frames, SNAG_ECHO_FRAMES,
                    memory_order_relaxed);
                atomic_fetch_add_explicit(&owner->raw_energy, raw, memory_order_relaxed);
                atomic_fetch_add_explicit(&owner->filtered_energy, clean, memory_order_relaxed);
                atomic_fetch_add_explicit(
                    &owner->reference_energy, reference, memory_order_relaxed);
            }
            if (snag_pcm_available(&owner->input) > 48000u - SNAG_ECHO_FRAMES ||
                snag_pcm_write(&owner->input, captured, SNAG_ECHO_FRAMES) != SNAG_ECHO_FRAMES) {
                return -1;
            }
            owner->echo_capture_slot ^= 1u;
        }
    }
    return 0;
}

static void
callback(ma_device *device, void *output, const void *input, ma_uint32 frames)
{
    struct snag_audio_device *owner = device->pUserData;
    bool debug = atomic_load_explicit(&owner->debug, memory_order_relaxed);
    struct audio_recording *recording =
        atomic_load_explicit(&owner->recording, memory_order_acquire);
    uint64_t record_ms = recording ? snag_monotonic_ms() : 0u;
    if (owner->capture &&
        !atomic_flag_test_and_set_explicit(&owner->clock_gate, memory_order_acquire)) {
        /* Use the block's first coordinate, as in the capture ring. This
         * application callback clock is not a physical ADC timestamp. */
        owner->clock_frames = (uint32_t)owner->capture_clock;
        atomic_store_explicit(&owner->callback_ms, snag_monotonic_ms(), memory_order_relaxed);
        atomic_flag_clear_explicit(&owner->clock_gate, memory_order_release);
    } else if (!owner->capture && debug) {
        atomic_store_explicit(&owner->callback_ms, snag_monotonic_ms(), memory_order_relaxed);
    }
    if (debug) atomic_fetch_add_explicit(&owner->callbacks, 1u, memory_order_relaxed);
    unsigned int gate = atomic_load_explicit(&owner->mute, memory_order_acquire);
    /* The reference includes exactly what this callback renders, including silence. */
    if (owner->playback && output) {
        uint32_t count = frames * owner->channels;
        memset(output, 0, (size_t)count * sizeof(int16_t));
        bool held = atomic_flag_test_and_set_explicit(&owner->playback_gate, memory_order_acquire);
        if (!held) {
            if (atomic_load_explicit(&owner->fault, memory_order_acquire)) {
                snag_pcm_discard(&owner->output);
            } else if (!owner->playback_paused) {
                uint32_t n = owner->capture ? snag_pcm_playout_read(
                                                   &owner->playout, &owner->output, output, count)
                                            : snag_pcm_read(&owner->output, output, count);
                atomic_fetch_add_explicit(
                    &owner->delivered, n / owner->channels, memory_order_relaxed);
            }
            atomic_flag_clear_explicit(&owner->playback_gate, memory_order_release);
        }
        if (recording) record_push(recording, 1u, output, frames, owner->capture_clock, record_ms);
        /* Muted capture does not enter the DSP. Retain its playback tail for
         * unmute; active capture measures each complete DSP reference frame. */
        if (owner->capture && (gate & 1u))
            reference_activity(owner, output, count, owner->capture_clock + frames);
    }
    if (!owner->capture) return;
    uint64_t position = owner->capture_clock;
    owner->capture_clock += frames;
    if (gate & 1u) {
        owner->capturing = false;
        /* No DSP access follows this acknowledgement; unmute may reset it. */
        atomic_store_explicit(&owner->silenced, gate, memory_order_release);
    } else if (!atomic_load_explicit(&owner->fault, memory_order_relaxed)) {
        /* The capture producer owns converter history. Its acknowledged
         * boundary also excludes older duplex/fixed-callback buffers. */
        if (owner->device_ready) {
            ma_uint64 boundary;
            ma_result result = ma_device_capture_boundary(device, gate - 1u, &boundary);
            if (result == MA_BUSY) {
                if (output) reference_activity(owner, output, frames * owner->channels,
                    owner->capture_clock);
                return;
            }
            if (result != MA_SUCCESS) {
                atomic_store_explicit(&owner->fault, SNAG_AUDIO_BUFFER_FAULT, memory_order_release);
                return;
            }
            if (device->capture.callbackFrameIndex < boundary) {
                uint64_t stale = boundary - device->capture.callbackFrameIndex;
                uint32_t skipped = stale < frames ? (uint32_t)stale : frames;
                if (output) reference_activity(owner, output, skipped * owner->channels,
                    position + skipped);
                if (stale >= frames) return;
                frames -= (uint32_t)stale;
                position += stale;
                if (input) input = (const int16_t *)input + stale;
                if (output) output = (int16_t *)output + stale * owner->channels;
            }
        }
        if (!owner->capturing) {
            /* Published before the first ring write after unmute. */
            atomic_store_explicit(&owner->capture_base, position, memory_order_relaxed);
            owner->capturing = true;
        }
        if (recording && atomic_load_explicit(&owner->mute, memory_order_acquire) == gate)
            record_push(recording, 0u, input, frames, position, record_ms);
        if (!input || capture_pcm(owner, input, output, frames) < 0) {
            atomic_store_explicit(&owner->fault, SNAG_AUDIO_BUFFER_FAULT, memory_order_release);
        }
    }
}

static void
notification(const ma_device_notification *event)
{
    if (event->type == ma_device_notification_type_capture_error) {
        struct snag_audio_device *owner = event->pDevice->pUserData;
        atomic_store_explicit(&owner->fault, SNAG_AUDIO_CAPTURE_LOST, memory_order_release);
        atomic_fetch_or_explicit(&owner->mute, 1u, memory_order_release);
        return;
    }
    if (event->type == ma_device_notification_type_stopped ||
        event->type == ma_device_notification_type_interruption_began ||
        event->type == ma_device_notification_type_rerouted) {
        struct snag_audio_device *owner = event->pDevice->pUserData;
        atomic_fetch_or_explicit(&owner->mute, 1u, memory_order_release);
        atomic_store_explicit(&owner->fault, SNAG_AUDIO_DEVICE_FAULT, memory_order_release);
    }
}

static const ma_device_id *
select_device(const ma_device_info *list, ma_uint32 count, const char *name, bool *valid)
{
    const ma_device_id *found = NULL;
    *valid = true;
    if (!name || !*name) return NULL;
    for (ma_uint32 i = 0; i < count; ++i)
        if (!strcmp(list[i].name, name)) {
            if (found) {
                *valid = false;
                return NULL;
            }
            found = &list[i].id;
        }
    *valid = found != NULL;
    return found;
}

int
snag_audio_devices(struct snag_buf *out, char *error, size_t size)
{
    ma_context context;
    if (ma_context_init(NULL, 0, NULL, &context) != MA_SUCCESS) {
        snag_errorf(error, size, "No supported audio backend is available");
        return -1;
    }
    ma_device_info *play, *capture;
    ma_uint32 play_count, capture_count;
    int rc = -1;
    if (ma_context_get_devices(&context, &play, &play_count, &capture, &capture_count) ==
            MA_SUCCESS &&
        play_count <= 256u && capture_count <= 256u) {
        rc = snag_buf_printf(
            out, "Audio devices (exact names; empty selection uses system default):\n");
        for (ma_uint32 i = 0; !rc && i < play_count; ++i)
            rc = snag_buf_printf(
                out, "playback: %s%s\n", play[i].name, play[i].isDefault ? " [default]" : "");
        for (ma_uint32 i = 0; !rc && i < capture_count; ++i)
            rc = snag_buf_printf(
                out, "capture: %s%s\n", capture[i].name, capture[i].isDefault ? " [default]" : "");
    }
    ma_context_uninit(&context);
    if (rc) snag_errorf(error, size, "Audio device enumeration failed or exceeded its bound");
    return rc;
}

int
snag_audio_record(struct snag_audio_device *owner, int session_dir, const char *id)
{
    if (!owner || !owner->capture || !owner->playback || owner->channels != 1u ||
        atomic_load_explicit(&owner->recording, memory_order_relaxed)) return snag_errno(EINVAL);
    struct audio_recording *recording = NULL;
    if (record_open(&recording, session_dir, id) < 0) return -1;
    atomic_store_explicit(&owner->recording, recording, memory_order_release);
    return 0;
}

void
snag_audio_close_recorded(struct snag_audio_device *owner, struct snag_audio_recording *summary)
{
    if (!owner) return;
    if (owner->device_ready) ma_device_uninit(&owner->device);
    struct audio_recording *recording =
        atomic_load_explicit(&owner->recording, memory_order_relaxed);
    if (recording) record_close(recording, summary);
    if (owner->context_ready) ma_context_uninit(&owner->context);
    if (owner->echo) speex_echo_state_destroy(owner->echo);
    memset(owner->echo_capture, 0, sizeof(owner->echo_capture));
    memset(owner->echo_filtered, 0, sizeof(owner->echo_filtered));
    if (owner->input_samples) memset(owner->input_samples, 0, 65536u * sizeof(int16_t));
    free(owner->input_samples);
    free(owner->output_samples);
    free(owner);
}

void
snag_audio_close(struct snag_audio_device *owner)
{
    snag_audio_close_recorded(owner, NULL);
}

static struct snag_audio_device *
audio_buffers(bool capture, bool playback, unsigned int channels)
{
    struct snag_audio_device *owner = calloc(1u, sizeof(*owner));
    if (!owner) return NULL;
    owner->capture = capture;
    owner->playback = playback;
    owner->channels = channels;
    atomic_init(&owner->mute, capture && playback ? 1u : 0u);
    atomic_init(&owner->silenced, 0u);
    atomic_init(&owner->fault, 0u);
    atomic_init(&owner->delivered, 0u);
    atomic_flag_clear(&owner->playback_gate);
    atomic_flag_clear(&owner->clock_gate);
    atomic_init(&owner->capture_base, 0u);
    atomic_init(&owner->echo_until, 0u);
    atomic_init(&owner->debug, false);
    atomic_init(&owner->recording, NULL);
    atomic_init(&owner->callbacks, 0u);
    atomic_init(&owner->callback_ms, 0u);
    atomic_init(&owner->capture_frames, 0u);
    atomic_init(&owner->raw_energy, 0u);
    atomic_init(&owner->filtered_energy, 0u);
    atomic_init(&owner->reference_energy, 0u);
    snag_pcm_playout_init(&owner->playout, 480u * channels);
    if (capture) {
        owner->input_samples = calloc(65536u, sizeof(int16_t));
        if (snag_pcm_init(&owner->input, owner->input_samples, 65536u) < 0) goto failed;
    }
    if (playback) {
        owner->output_samples = calloc(1048576u * channels, sizeof(int16_t));
        if (snag_pcm_init(&owner->output, owner->output_samples, 1048576u * channels) < 0)
            goto failed;
    }
    if (capture && playback) {
        int rate = 24000;
        owner->echo = speex_echo_state_init_mc(SNAG_ECHO_FRAMES, rate / 4, 1, (int)channels);
        if (!owner->echo ||
            speex_echo_ctl(owner->echo, SPEEX_ECHO_SET_SAMPLING_RATE, &rate) < 0)
            goto failed;
    }
    return owner;
failed:
    snag_audio_close(owner);
    return NULL;
}

int
snag_audio_open(bool capture, bool playback, unsigned int channels, const char *input_name,
    const char *output_name, struct snag_audio_device **out, char *error, size_t size)
{
    *out = NULL;
    if ((!capture && !playback) || channels < 1u || channels > 2u) return -1;
    struct snag_audio_device *owner = audio_buffers(capture, playback, channels);
    if (!owner) return -1;
    if (ma_context_init(NULL, 0, NULL, &owner->context) != MA_SUCCESS) goto failed;
    owner->context_ready = true;
    ma_device_config config =
        ma_device_config_init(capture ? (playback ? ma_device_type_duplex : ma_device_type_capture)
                                      : ma_device_type_playback);
    ma_device_info *play, *inputs;
    ma_uint32 play_count, input_count;
    if (ma_context_get_devices(&owner->context, &play, &play_count, &inputs, &input_count) !=
        MA_SUCCESS)
        goto failed;
    bool valid;
    if (capture) {
        config.capture.pDeviceID = select_device(inputs, input_count, input_name, &valid);
        if (!valid) goto failed;
        config.capture.format = ma_format_s16;
        config.capture.channels = 1;
    }
    if (playback) {
        config.playback.pDeviceID = select_device(play, play_count, output_name, &valid);
        if (!valid) goto failed;
        config.playback.format = ma_format_s16;
        config.playback.channels = channels;
    }
    config.sampleRate = 24000;
    config.periodSizeInMilliseconds = 20;
    config.dataCallback = callback;
    config.notificationCallback = notification;
    config.pUserData = owner;
    if (ma_device_init(&owner->context, &config, &owner->device) != MA_SUCCESS) goto failed;
    owner->device_ready = true;
    if (ma_device_start(&owner->device) != MA_SUCCESS) goto failed;
    *out = owner;
    return 0;
failed:
    snag_errorf(error, size,
        "Cannot open/start requested audio device; check permission, exact names and backend "
        "availability");
    snag_audio_close(owner);
    return -1;
}

uint32_t
snag_audio_capture(
    struct snag_audio_device *owner, int16_t *samples, uint32_t frames, uint32_t *position)
{
    if (!owner->capture || (atomic_load(&owner->mute) & 1u) || atomic_load(&owner->fault)) {
        return 0u;
    }
    uint32_t count = snag_pcm_read(&owner->input, samples, frames);
    if (count) {
        if (position) {
            *position = (uint32_t)(
                atomic_load_explicit(&owner->capture_base, memory_order_relaxed) +
                owner->capture_read);
        }
        owner->capture_read += count;
    }
    return count;
}

uint32_t
snag_audio_play(struct snag_audio_device *owner, const int16_t *samples, uint32_t frames)
{
    if (!owner->playback || atomic_load(&owner->fault)) return 0;
    uint32_t pending = snag_pcm_available(&owner->output) / owner->channels;
    if (pending > 720000u) return 0;
    if (frames > 720000u - pending) frames = 720000u - pending;
    return snag_pcm_write(&owner->output, samples, frames * owner->channels) / owner->channels;
}
static int
playback_lock(struct snag_audio_device *owner)
{
    if (!owner || !owner->playback) return -1;
    uint64_t deadline = snag_monotonic_ms() + 1000u;
    while (atomic_flag_test_and_set_explicit(&owner->playback_gate, memory_order_acquire)) {
        if (snag_monotonic_ms() >= deadline) return -1;
        (void)snag_sleep_ms(1u);
    }
    return 0;
}

int
snag_audio_pause(struct snag_audio_device *owner, bool paused, uint32_t *cursor)
{
    if (playback_lock(owner)) return -1;
    if (cursor) *cursor = atomic_load_explicit(&owner->delivered, memory_order_relaxed);
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
    if (owner->interrupt_hook) owner->interrupt_hook(owner->interrupt_opaque);
#endif
    owner->playback_paused = paused;
    atomic_flag_clear_explicit(&owner->playback_gate, memory_order_release);
    return 0;
}

int
snag_audio_interrupt(struct snag_audio_device *owner, uint32_t *cursor)
{
    if (playback_lock(owner)) return -1;
    if (cursor) *cursor = atomic_load_explicit(&owner->delivered, memory_order_relaxed);
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
    if (owner->interrupt_hook) owner->interrupt_hook(owner->interrupt_opaque);
#endif
    snag_pcm_flush(&owner->output);
    snag_audio_finish(owner);
    owner->playback_paused = false;
    atomic_flag_clear_explicit(&owner->playback_gate, memory_order_release);
    return 0;
}
void
snag_audio_finish(struct snag_audio_device *owner)
{
    if (owner->playback) snag_pcm_playout_end(&owner->playout, &owner->output);
}
uint32_t
snag_audio_gaps(const struct snag_audio_device *owner)
{
    return atomic_load_explicit(&owner->playout.gaps, memory_order_relaxed);
}
int
snag_audio_mute(struct snag_audio_device *owner, bool mute)
{
    if (!owner->capture) return -1;
    unsigned int gate = atomic_load(&owner->mute);
    if (mute) {
        if (!(gate & 1u)) atomic_store(&owner->mute, gate + 1u);
        return 0;
    }
    if (!(gate & 1u)) return 0;
    if (atomic_load_explicit(&owner->silenced, memory_order_acquire) != gate) return 1;
    if (owner->device_ready && ma_device_reset_capture(&owner->device, gate) != MA_SUCCESS)
        return -1;
    snag_pcm_discard(&owner->input);
    owner->capture_read = 0u;
    if (owner->echo) {
        owner->echo_frames = 0u;
        memset(owner->echo_capture, 0, sizeof(owner->echo_capture));
        memset(owner->echo_filtered, 0, sizeof(owner->echo_filtered));
        memset(owner->echo_render, 0, sizeof(owner->echo_render));
        speex_echo_state_reset(owner->echo);
    }
    atomic_store(&owner->mute, gate + 1u);
    return 0;
}
#ifdef SNAJPAGENT_TEST_TRANSPORT_ENDPOINTS
/* Drive the backend's real capture-loss notification without a hardware device.
 * Its ring/converter are independent of the live fixture callback's buffers. */
int
snag_audio_fixture_capture_overrun(struct snag_audio_device *owner)
{
    ma_device device = {0};
    device.type = ma_device_type_duplex;
    device.pUserData = owner;
    device.onNotification = notification;
    device.capture.format = device.capture.internalFormat = ma_format_s16;
    device.capture.channels = device.capture.internalChannels = 1u;
    ma_data_converter_config config = ma_data_converter_config_init(
        ma_format_s16, ma_format_s16, 1u, 1u, 24000u, 24000u);
    if (ma_data_converter_init(&config, NULL, &device.capture.converter) != MA_SUCCESS) return -1;
    if (ma_duplex_rb_init(ma_format_s16, 1u, 24000u, 24000u, 480u, NULL,
            &device.duplexRB) != MA_SUCCESS) {
        ma_data_converter_uninit(&device.capture.converter, NULL);
        return -1;
    }
    int16_t input[2880] = {0};
    int rc = ma_device_handle_backend_data_callback(&device, NULL, input, 2880u);
    ma_duplex_rb_uninit(&device.duplexRB);
    ma_data_converter_uninit(&device.capture.converter, NULL);
    return rc;
}

struct snag_audio_device *
snag_audio_fixture_duplex(void)
{
    struct snag_audio_device *owner = audio_buffers(true, true, 1u);
    if (owner) owner->device.pUserData = owner;
    return owner;
}

void
snag_audio_fixture_period(struct snag_audio_device *owner, uint32_t frames)
{
    owner->device.playback.internalSampleRate = 24000u;
    owner->device.playback.internalPeriodSizeInFrames = frames;
    owner->device.playback.internalPeriods = 2u;
}

void
snag_audio_fixture_io(
    struct snag_audio_device *owner, int16_t *out, const int16_t *in, uint32_t frames)
{
    callback(&owner->device, out, in, frames);
}

void
snag_audio_fixture_interrupt_hook(
    struct snag_audio_device *owner, void (*hook)(void *), void *opaque)
{
    owner->interrupt_hook = hook;
    owner->interrupt_opaque = opaque;
}

/* Exercise the actual callback/gate without initializing any backend. */
int
snag_audio_fixture_capture(void)
{
    struct snag_audio_device owner = {0};
    int16_t ring[1024];
    int16_t input[480];
    int16_t out[480];
    owner.capture = true;
    owner.device.pUserData = &owner;
    atomic_init(&owner.mute, 1u);
    atomic_init(&owner.silenced, 0u);
    atomic_init(&owner.fault, 0u);
    atomic_init(&owner.delivered, 0u);
    atomic_init(&owner.capture_base, 0u);
    atomic_init(&owner.echo_until, 0u);
    if (snag_pcm_init(&owner.input, ring, 1024u) < 0) return -1;
    for (size_t i = 0; i < 480u; ++i) input[i] = (int16_t)i;
    callback(&owner.device, NULL, input, 480u);
    uint32_t position = UINT32_MAX;
    if (snag_audio_capture(&owner, out, 480u, &position) || snag_pcm_available(&owner.input) ||
        position != UINT32_MAX)
        return -1;
    if (snag_audio_mute(&owner, false)) return -1;
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_capture(&owner, out, 200u, &position) != 200u || position != 480u ||
        snag_audio_capture(&owner, out + 200u, 280u, &position) != 280u || position != 680u ||
        memcmp(input, out, sizeof(input)))
        return -1;
    if (snag_audio_capture(&owner, out, 480u, &position) || position != 680u) return -1;
    /* The unread prefix and the muted callback both advance capture time. */
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_mute(&owner, true) || snag_audio_capture(&owner, out, 480u, &position) ||
        snag_audio_mute(&owner, false) != 1)
        return -1;
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_mute(&owner, false) || snag_pcm_available(&owner.input)) return -1;
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_capture(&owner, out, 480u, &position) != 480u || position != 1920u ||
        memcmp(input, out, sizeof(input)))
        return -1;
    /* Sample positions wrap without interrupting a partially consumed frame. */
    if (snag_audio_mute(&owner, true)) return -1;
    owner.capture_clock = UINT32_MAX - 719u;
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_mute(&owner, false)) return -1;
    callback(&owner.device, NULL, input, 480u);
    if (snag_audio_capture(&owner, out, 240u, &position) != 240u || position != UINT32_MAX - 239u ||
        snag_audio_capture(&owner, out + 240u, 240u, &position) != 240u || position != 0u ||
        memcmp(input, out, sizeof(input)))
        return -1;
    callback(&owner.device, NULL, input, 480u);
    return snag_audio_capture(&owner, out, 480u, &position) == 480u && position == 240u &&
                   !memcmp(input, out, sizeof(input))
               ? 0
               : -1;
}
#endif
int
snag_audio_fault(const struct snag_audio_device *owner)
{
    return (int)atomic_load(&owner->fault);
}
uint32_t
snag_audio_pending(const struct snag_audio_device *owner)
{
    return owner->playback ? snag_pcm_available(&owner->output) / owner->channels : 0;
}
uint32_t
snag_audio_delivered(const struct snag_audio_device *owner)
{
    return atomic_load(&owner->delivered);
}
void
snag_audio_debug(struct snag_audio_device *owner, bool enabled)
{
    if (owner) atomic_store_explicit(&owner->debug, enabled, memory_order_relaxed);
}

void
snag_audio_metrics(const struct snag_audio_device *owner, struct snag_audio_metrics *out)
{
    memset(out, 0, sizeof(*out));
    if (!owner) return;
    out->callbacks = atomic_load_explicit(&owner->callbacks, memory_order_relaxed);
    out->callback_ms = atomic_load_explicit(&owner->callback_ms, memory_order_relaxed);
    out->capture_frames = atomic_load_explicit(&owner->capture_frames, memory_order_relaxed);
    out->raw_energy = atomic_load_explicit(&owner->raw_energy, memory_order_relaxed);
    out->filtered_energy = atomic_load_explicit(&owner->filtered_energy, memory_order_relaxed);
    out->reference_energy = atomic_load_explicit(&owner->reference_energy, memory_order_relaxed);
    out->capture_pending = owner->capture ? snag_pcm_available(&owner->input) : 0u;
    out->playback_pending = snag_audio_pending(owner);
    out->delivered = snag_audio_delivered(owner);
    out->gaps = snag_audio_gaps(owner);
    out->latency_ms = snag_audio_latency_ms(owner);
    out->fault = snag_audio_fault(owner);
}
uint32_t
snag_audio_latency_ms(const struct snag_audio_device *owner)
{
    uint64_t frames = (uint64_t)owner->device.playback.internalPeriodSizeInFrames *
                      owner->device.playback.internalPeriods;
    uint32_t rate = owner->device.playback.internalSampleRate;
    return rate ? (uint32_t)(frames * 1000u / rate) : 0;
}
#else
bool
snag_audio_capture_clock(struct snag_audio_device *owner, uint32_t *position, uint64_t *at_ms)
{
    (void)owner;
    (void)position;
    (void)at_ms;
    return false;
}
int
snag_audio_record(struct snag_audio_device *owner, int session_dir, const char *id)
{
    (void)owner;
    (void)session_dir;
    (void)id;
    return snag_errno(ENOSYS);
}

void
snag_audio_close_recorded(struct snag_audio_device *owner, struct snag_audio_recording *summary)
{
    (void)summary;
    snag_audio_close(owner);
}

void
snag_audio_debug(struct snag_audio_device *owner, bool enabled)
{
    (void)owner;
    (void)enabled;
}

void
snag_audio_metrics(const struct snag_audio_device *owner, struct snag_audio_metrics *out)
{
    (void)owner;
    memset(out, 0, sizeof(*out));
}
int
snag_audio_devices(struct snag_buf *out, char *error, size_t size)
{
    (void)out;
    snag_errorf(error, size, "This custom build excludes audio devices (WITH_AUDIO_DEVICE=0)");
    return -1;
}
int
snag_audio_open(bool capture, bool playback, unsigned int channels, const char *input,
    const char *output, struct snag_audio_device **device, char *error, size_t size)
{
    (void)capture;
    (void)playback;
    (void)channels;
    (void)input;
    (void)output;
    *device = NULL;
    return snag_audio_devices(NULL, error, size);
}
void
snag_audio_close(struct snag_audio_device *device)
{
    (void)device;
}
uint32_t
snag_audio_capture(struct snag_audio_device *d, int16_t *p, uint32_t n, uint32_t *position)
{
    (void)d;
    (void)p;
    (void)n;
    (void)position;
    return 0u;
}
uint32_t
snag_audio_play(struct snag_audio_device *d, const int16_t *p, uint32_t n)
{
    (void)d;
    (void)p;
    (void)n;
    return 0;
}
int
snag_audio_pause(struct snag_audio_device *d, bool paused, uint32_t *cursor)
{
    (void)d;
    (void)paused;
    (void)cursor;
    return -1;
}
int
snag_audio_interrupt(struct snag_audio_device *d, uint32_t *cursor)
{
    (void)d;
    (void)cursor;
    return -1;
}
void
snag_audio_finish(struct snag_audio_device *d)
{
    (void)d;
}
uint32_t
snag_audio_gaps(const struct snag_audio_device *d)
{
    (void)d;
    return 0;
}
int
snag_audio_mute(struct snag_audio_device *d, bool m)
{
    (void)d;
    (void)m;
    return -1;
}
int
snag_audio_fault(const struct snag_audio_device *d)
{
    (void)d;
    return 1;
}
uint32_t
snag_audio_pending(const struct snag_audio_device *d)
{
    (void)d;
    return 0;
}
uint32_t
snag_audio_delivered(const struct snag_audio_device *d)
{
    (void)d;
    return 0;
}
uint32_t
snag_audio_latency_ms(const struct snag_audio_device *d)
{
    (void)d;
    return 0;
}
#endif
