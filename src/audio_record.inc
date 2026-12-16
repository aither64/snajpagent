/* SPDX-License-Identifier: GPL-2.0-only */
/* Private debug recorder. The device callback is the sole queue producer;
 * the file writer never owns a device, microphone gate, or conversation. */
#define RECORD_BLOCK_FRAMES 480u
#define RECORD_QUEUE_BLOCKS 128u

struct recording_block {
    uint64_t frame, ms;
    unsigned int track, frames;
    int16_t pcm[RECORD_BLOCK_FRAMES];
};

struct audio_recording {
    FILE *index, *track[2];
    pthread_t writer;
    atomic_uint write, read;
    atomic_bool finished;
    struct snag_audio_recording summary;
    struct recording_block blocks[RECORD_QUEUE_BLOCKS];
};

static void
record_push(struct audio_recording *r, unsigned int track, const int16_t *input,
    uint32_t frames, uint64_t frame, uint64_t ms)
{
    if (!r || !input) return;
    while (frames) {
        unsigned int write = atomic_load_explicit(&r->write, memory_order_relaxed);
        unsigned int read = atomic_load_explicit(&r->read, memory_order_acquire);
        if (write - read == RECORD_QUEUE_BLOCKS) {
            r->summary.dropped[track] += frames;
            return;
        }
        unsigned int n = frames < RECORD_BLOCK_FRAMES ? frames : RECORD_BLOCK_FRAMES;
        struct recording_block *b = &r->blocks[write % RECORD_QUEUE_BLOCKS];
        b->track = track;
        b->frame = frame;
        b->ms = ms;
        b->frames = n;
        memcpy(b->pcm, input, (size_t)n * sizeof(*input));
        atomic_store_explicit(&r->write, write + 1u, memory_order_release);
        input += n;
        frame += n;
        frames -= n;
    }
}

static void *
record_writer(void *opaque)
{
    struct audio_recording *r = opaque;
    for (;;) {
        unsigned int read = atomic_load_explicit(&r->read, memory_order_relaxed);
        bool finished = atomic_load_explicit(&r->finished, memory_order_acquire);
        if (read == atomic_load_explicit(&r->write, memory_order_acquire)) {
            if (finished) break;
            snag_sleep_ms(20u);
            continue;
        }
        const struct recording_block *b = &r->blocks[read % RECORD_QUEUE_BLOCKS];
        if (!r->summary.failed) {
            unsigned char pcm[RECORD_BLOCK_FRAMES * 2u];
            for (unsigned int i = 0; i < b->frames; ++i) {
                uint16_t s = (uint16_t)b->pcm[i];
                pcm[i * 2u] = (unsigned char)s;
                pcm[i * 2u + 1u] = (unsigned char)(s >> 8u);
            }
            unsigned int track = b->track;
            if (fwrite(pcm, 2u, b->frames, r->track[track]) != b->frames ||
                fprintf(r->index, "%u\t%llu\t%u\t%llu\t%llu\n", track,
                    (unsigned long long)b->frame, b->frames, (unsigned long long)b->ms,
                    (unsigned long long)r->summary.frames[track]) < 0)
                r->summary.failed = true;
            else
                r->summary.frames[track] += b->frames;
        }
        atomic_store_explicit(&r->read, read + 1u, memory_order_release);
    }
    return NULL;
}

static void
record_close(struct audio_recording *r, struct snag_audio_recording *summary)
{
    atomic_store_explicit(&r->finished, true, memory_order_release);
    pthread_join(r->writer, NULL);
    for (unsigned int i = 0; i < 2; ++i)
        if (fclose(r->track[i]) != 0) r->summary.failed = true;
    if (fclose(r->index) != 0) r->summary.failed = true;
    if (summary) *summary = r->summary;
    snag_secret_clear(r, sizeof(*r));
    free(r);
}

static int
record_open(struct audio_recording **out, int directory, const char *id)
{
    if (!id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN)) return snag_errno(EINVAL);
    struct audio_recording *r = calloc(1u, sizeof(*r));
    if (!r) return -1;
    char path[3][80];
    const char *suffix[] = {"mic.s16le", "playback.s16le", "index.tsv"};
    FILE **files[] = {&r->track[0], &r->track[1], &r->index};
    unsigned int created = 0;
    int saved;
    for (unsigned int i = 0; i < 3; ++i) {
        snprintf(path[i], sizeof(path[i]), "voice-audio-%s-%s", id, suffix[i]);
        int fd = snag_create_private_at(directory, path[i], true);
        if (fd < 0) goto failed;
        ++created;
        if (!(*files[i] = fdopen(fd, "wb"))) {
            saved = errno;
            (void)close(fd);
            errno = saved;
            goto failed;
        }
    }
    if (fputs("track\tcallback_frame\tframes\tmonotonic_ms\tfile_frame\n", r->index) == EOF)
        goto failed;
    atomic_init(&r->write, 0u);
    atomic_init(&r->read, 0u);
    atomic_init(&r->finished, false);
    int rc = pthread_create(&r->writer, NULL, record_writer, r);
    if (rc) {
        errno = rc;
        goto failed;
    }
    *out = r;
    return 0;
failed:
    saved = errno;
    for (unsigned int i = 0; i < created; ++i) {
        if (*files[i]) (void)fclose(*files[i]);
        (void)snag_unlink_at(directory, path[i], false);
    }
    free(r);
    return snag_errno(saved);
}
