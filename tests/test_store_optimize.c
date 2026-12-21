/* SPDX-License-Identifier: GPL-2.0-only */
#include "fixture_store_binary.h"
#include "fs.h"
#include "store_binary_legacy.h"
#include "store_binary_wire.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zstd.h>

void test_store_optimize(void);
int fixture_storage_command(const char *operation, const char *path);
int fixture_pager_append(const char *journal_path, const char *index_path);

/* Expose exact canonical record bytes, including unknown optional metadata;
 * the public semantic history deliberately omits those records. */
int
fixture_storage_command(const char *operation, const char *path)
{
    bool append = !strcmp(operation, "--append-optional");
    int fd = append ? snag_open_history(path) : snag_open_read(path, false);
    assert(fd >= 0);
    struct snag_buf bytes = {.max = SNAG_BINARY_BATCH_MAX};
    if (!strcmp(operation, "--archive-bytes")) {
        assert(!snag_buf_read(&bytes, fd));
        unsigned char *decoded = malloc(SNAG_MAX_EVENT_LINE);
        assert(decoded);
        size_t size = ZSTD_decompress(decoded, SNAG_MAX_EVENT_LINE, bytes.data, bytes.len);
        assert(!ZSTD_isError(size));
        assert(fwrite(decoded, 1u, size, stdout) == size);
        free(decoded);
    } else {
        unsigned char header[SNAG_BINARY_HEADER_SIZE];
        assert(snag_pread(fd, header, sizeof(header), 0) == sizeof(header));
        struct snag_binary_identity identity;
        struct snag_binary_anchor cursor;
        assert(!snag_binary_header_decode(header, sizeof(header), &identity, &cursor));
        snag_file_info info;
        assert(!snag_fstat(fd, &info));
        uint64_t timestamp = 0u;
        while (cursor.end < (uint64_t)info.st_size) {
            struct snag_binary_batch batch;
            struct snag_binary_anchor next;
            assert(!snag_binary_batch_read(fd, info.st_size, &cursor, &bytes, &batch, &next));
            size_t size = batch.size - SNAG_BINARY_BATCH_HEADER_SIZE -
                          SNAG_BINARY_BATCH_FOOTER_SIZE;
            if (!append)
                assert(fwrite(batch.data + SNAG_BINARY_BATCH_HEADER_SIZE, 1u, size, stdout) ==
                       size);
            size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
            struct snag_binary_record record;
            uint64_t sequence;
            while (!snag_binary_record_next(&batch, &offset, &record, &sequence))
                timestamp = record.timestamp_ms;
            cursor = next;
        }
        if (append) {
            static const unsigned char payload[] = "unknown optional metadata\0exact bytes";
            struct snag_binary_record record = {.kind = 65534u, .version = 9u,
                .flags = SNAG_BINARY_RECORD_OPTIONAL, .timestamp_ms = timestamp + 1u,
                .payload = payload, .size = sizeof(payload)};
            struct snag_buf encoded = {.max = SNAG_BINARY_BATCH_MAX};
            struct snag_buf wire = {.max = SNAG_BINARY_WIRE_BATCH_MAX};
            assert(!snag_binary_batch_encode(&encoded, &cursor, &record, 1u, cursor.turns, NULL));
            assert(!snag_binary_wire_encode(&wire, encoded.data, encoded.len));
            assert(!snag_write_full(fd, wire.data, wire.len));
            snag_buf_free(&encoded);
            snag_buf_free(&wire);
        }
    }
    snag_buf_free(&bytes);
    assert(!close(fd));
    return 0;
}

/* The Python fixture supplies semantic records in batch order. Use the normal
 * native codecs so the pager sees real boundaries and membership paths. */
static void
pager_fixture_batch(const json_t *input, struct snag_binary_anchor *before,
    const struct snag_binary_identity *identity, struct snag_binary_index_tree *tree,
    int journal, int index, struct snag_buf *scratch, uint64_t *time, bool check_budget)
{
    size_t count = json_array_size(input);
    assert(count && count <= 8u);
    struct snag_binary_record records[8] = {0};
    struct snag_buf payloads[8] = {0};
    uint64_t turns = before->turns;
    for (size_t i = 0u; i < count; ++i) {
        const json_t *record = json_array_get(input, i);
        const char *type = snag_json_string(record, "type");
        json_t *data = json_object_get(record, "data");
        struct snag_buf *payload = &payloads[i];
        payload->max = SNAG_MAX_EVENT_LINE;
        assert(type && data);
        if (!strcmp(type, "turn_projection")) {
            assert(count == 1u && !snag_json_canonical(data, payload));
            records[i].kind = SNAG_BINARY_PUBLIC_PROJECTION;
            records[i].flags = SNAG_BINARY_RECORD_OPTIONAL;
            records[i].version = SNAG_BINARY_TURN_PROJECTION_VERSION;
        } else if (!strcmp(type, "projection")) {
            assert(count == 1u);
            char hash[SNAG_SHA256_HEX_LEN + 1u];
            for (size_t j = 0u; j < sizeof(before->digest); ++j)
                snprintf(hash + 2u * j, 3u, "%02x", (unsigned int)before->digest[j]);
            json_t *terminal = json_pack("{s:I,s:I,s:s}", "seq",
                (json_int_t)(before->next_seq - 1u), "end", (json_int_t)before->end,
                "sha256", hash);
            assert(terminal && !json_object_set_new(data, "terminal", terminal));
            assert(!json_object_set_new(data, "created_ms", json_integer(identity->created_ms)));
            assert(!snag_json_canonical(data, payload));
            records[i].kind = SNAG_BINARY_PUBLIC_PROJECTION;
            records[i].flags = SNAG_BINARY_RECORD_OPTIONAL;
            records[i].version = SNAG_BINARY_DIRECT_PROJECTION_VERSION;
        } else {
            enum snag_binary_kind kind;
            assert(!snag_binary_legacy_encode(payload, type, data, &kind));
            if (kind == SNAG_BINARY_TURN_STARTED) ++turns;
            records[i].kind = kind;
            records[i].version = snag_binary_event_version(kind);
        }
        records[i].timestamp_ms = ++*time;
        records[i].payload = payload->data;
        records[i].size = payload->len;
    }
    struct snag_binary_anchor after;
    struct snag_buf decoded = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf wire = {.max = SNAG_BINARY_WIRE_BATCH_MAX};
    struct snag_buf entries = {.max = SNAG_BINARY_INDEX_BATCH_MAX + 2048u};
    assert(!snag_binary_batch_encode(&decoded, before, records, (uint32_t)count, turns, &after));
    assert(!snag_binary_wire_encode(&wire, decoded.data, decoded.len));
    assert(!snag_binary_index_tree_append_batch(&entries, tree, identity, before, &after,
        decoded.data, decoded.len));
    assert(!snag_write_full(journal, wire.data, wire.len));
    assert(!snag_write_full(index, entries.data, entries.len));
    if (check_budget) {
        struct snag_binary_anchor checked;
        struct snag_binary_batch batch;
        size_t cost = wire.len > decoded.len ? wire.len : decoded.len;
        size_t budget = cost - 1u;
        assert(snag_binary_batch_read_budgeted(journal, after.end, before, scratch,
            &batch, &checked, &budget) == 2 && budget == cost - 1u);
        budget = cost;
        assert(!snag_binary_batch_read_budgeted(journal, after.end, before, scratch,
            &batch, &checked, &budget) && !budget);
        assert(checked.next_seq == after.next_seq && checked.end == after.end &&
            !memcmp(checked.digest, after.digest, sizeof(after.digest)));
        budget = cost;
        assert(snag_binary_batch_read_budgeted(journal, after.end - 1u, before, scratch,
            &batch, &checked, &budget) < 0 && budget == cost);
    }
    *before = after;
    snag_buf_free(&entries);
    snag_buf_free(&wire);
    snag_buf_free(&decoded);
    for (size_t i = 0u; i < count; ++i) snag_buf_free(&payloads[i]);
}

int
fixture_pager_append(const char *journal_path, const char *index_path)
{
    int journal = snag_open_history(journal_path), index = snag_open_history(index_path);
    assert(journal >= 0 && index >= 0);
    snag_file_info journal_info, index_info;
    assert(!snag_fstat(journal, &journal_info) && !snag_fstat(index, &index_info));
    struct snag_binary_identity identity;
    struct snag_binary_anchor before;
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    assert(snag_pread(journal, header, sizeof(header), 0) == sizeof(header));
    assert(!snag_binary_header_decode(header, sizeof(header), &identity, &before));
    if (!index_info.st_size) {
        unsigned char encoded[SNAG_BINARY_INDEX_HEADER_SIZE];
        snag_binary_index_header_encode(encoded, &identity);
        assert(!snag_write_full(index, encoded, sizeof(encoded)));
    }
    struct snag_binary_index_tree tree = {0};
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    uint64_t time = identity.created_ms;
    while (before.end < (uint64_t)journal_info.st_size) {
        struct snag_binary_batch batch;
        struct snag_binary_anchor after;
        struct snag_buf entries = {.max = SNAG_BINARY_INDEX_BATCH_MAX + 2048u};
        assert(!snag_binary_batch_read(journal, journal_info.st_size, &before, &scratch,
            &batch, &after));
        size_t offset = SNAG_BINARY_BATCH_HEADER_SIZE;
        struct snag_binary_record record;
        uint64_t sequence;
        while (!snag_binary_record_next(&batch, &offset, &record, &sequence))
            time = record.timestamp_ms;
        assert(!snag_binary_index_tree_append_batch(index_info.st_size ? NULL : &entries,
            &tree, &identity, &before, &after, batch.data, batch.size));
        if (entries.len) assert(!snag_write_full(index, entries.data, entries.len));
        snag_buf_free(&entries);
        before = after;
    }
    int64_t index_end;
    assert(!snag_binary_index_end(tree.count, &index_end));
    assert(!snag_fstat(index, &index_info) && index_info.st_size == index_end);
    struct snag_buf line = {.max = 8u * SNAG_MAX_EVENT_LINE};
    bool first = true;
    for (int c; (c = getchar()) != EOF;) {
        if (c != '\n') {
            assert(!snag_buf_putc(&line, (unsigned char)c));
            continue;
        }
        json_t *input = json_loadb((const char *)line.data, line.len, JSON_REJECT_DUPLICATES, NULL);
        pager_fixture_batch(input, &before, &identity, &tree, journal, index, &scratch,
            &time, first);
        json_decref(input);
        snag_buf_reset(&line);
        first = false;
        printf("{\"seq\":%" PRIu64 ",\"end\":%" PRIu64 ",\"sha256\":\"", before.next_seq - 1u,
            before.end);
        for (size_t i = 0u; i < sizeof(before.digest); ++i)
            printf("%02x", (unsigned int)before.digest[i]);
        puts("\"}");
    }
    assert(!ferror(stdin) && !line.len);
    snag_buf_free(&line);
    snag_buf_free(&scratch);
    assert(!close(index) && !close(journal));
    return 0;
}

void
test_store_optimize(void)
{
    struct snag_binary_identity identity = {.id = {1u}, .created_ms = 123u};
    unsigned char header[SNAG_BINARY_HEADER_SIZE];
    snag_binary_optimized_header_encode(header, &identity);
    assert(header[10] == 3u);
    struct snag_binary_anchor initial, after, tail;
    assert(!snag_binary_header_decode(header, sizeof(header), &identity, &initial));
    unsigned char *payload = malloc(2u * 1024u * 1024u);
    assert(payload);
    memset(payload, 'x', 2u * 1024u * 1024u);
    struct snag_binary_record records[16];
    for (size_t i = 0u; i < 16u; ++i) records[i] = (struct snag_binary_record){
        .kind = 7u, .version = 1u, .timestamp_ms = 124u + i,
        .payload = payload, .size = 32768u};
    struct snag_buf decoded = {.max = SNAG_BINARY_BATCH_MAX};
    struct snag_buf wire = {.max = SNAG_BINARY_WIRE_BATCH_MAX};
    struct snag_buf scratch = {.max = SNAG_BINARY_BATCH_MAX};
    assert(!snag_binary_batch_encode(&decoded, &initial, records, 16u, 0u, &after));
    assert(!snag_binary_batch_pack(&wire, &decoded, &initial, &after));
    assert(wire.len < decoded.len / 100u && after.end == sizeof(header) + wire.len);
    unsigned char *original = malloc(decoded.len);
    assert(original);
    size_t original_size = decoded.len;
    memcpy(original, decoded.data, decoded.len);
    char path[] = "/tmp/snag-packed-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && !unlink(path));
    assert(!snag_write_full(fd, header, sizeof(header)));
    assert(!snag_write_full(fd, wire.data, wire.len));
    struct snag_binary_batch batch;
    assert(!snag_binary_batch_read(fd, after.end, &initial, &scratch, &batch, &tail));
    assert(scratch.len == original_size && !memcmp(scratch.data, original, original_size));
    size_t verification = original_size - 1u;
    assert(snag_binary_batch_read_budgeted(fd, after.end, &initial, &scratch, &batch, &tail,
        &verification) == 2 && verification == original_size - 1u);
    verification = original_size;
    assert(!snag_binary_batch_read_budgeted(fd, after.end, &initial, &scratch, &batch, &tail,
        &verification) && !verification);

    assert(!memcmp(&tail, &after, sizeof(tail)));
    struct snag_binary_anchor before;
    assert(!snag_binary_batch_previous(fd, &after, &scratch, &batch, &before));
    assert(!memcmp(&before, &initial, sizeof(before)));
    struct snag_buf access_bytes = {.max = SIZE_MAX};
    struct snag_binary_checkpoint_index access;
    binary_fixture_access(fd, &after, &access_bytes, &access);
    assert(!snag_binary_checkpoint_batch_find(fd, &after, &access, 16u,
        &scratch, &batch, &before));
    struct snag_binary_index_entry location;
    assert(!snag_binary_checkpoint_index_find(&access, 16u, &location));
    assert(location.record_offset > after.end);
    struct snag_binary_index_tree tree = {0};
    struct snag_buf index_bytes = {.max = SNAG_BINARY_INDEX_TREE_BATCH_MAX};
    unsigned char index_header[SNAG_BINARY_INDEX_HEADER_SIZE], root[32];
    snag_binary_index_header_encode(index_header, &identity);
    assert(!snag_buf_append(&index_bytes, index_header, sizeof(index_header)));
    assert(!snag_binary_index_tree_append_batch(&index_bytes, &tree, &identity,
        &initial, &after, decoded.data, decoded.len));
    assert(!snag_binary_index_tree_root(&tree, root));
    char index_path[] = "/tmp/snag-packed-index-XXXXXX";
    int index_fd = mkstemp(index_path);
    assert(index_fd >= 0 && !unlink(index_path));
    assert(!snag_write_full(index_fd, index_bytes.data, index_bytes.len));
    struct snag_binary_index_entry verified;
    assert(!snag_binary_index_read_verified(index_fd, &identity, tree.count, root, 16u,
        &verified));
    assert(verified.record_offset == location.record_offset &&
        verified.batch_offset == location.batch_offset &&
        !memcmp(verified.batch_digest, location.batch_digest, sizeof(verified.batch_digest)));
    assert(!close(index_fd));
    snag_buf_free(&index_bytes);
    assert(!snag_binary_batch_find(fd, &after, 16u, &scratch, &batch, &before));
    assert(batch.first_seq == 1u && batch.count == 16u);
    snag_buf_free(&access_bytes);
    assert(snag_binary_batch_read(fd, after.end - 1u, &initial, &scratch, &batch, &tail) == 1);

    /* A normal raw append can follow a compressed block without rewriting it. */
    snag_buf_reset(&decoded);
    snag_buf_reset(&wire);
    assert(!snag_binary_batch_encode(&decoded, &after, records, 1u, 0u, &tail));
    assert(!snag_binary_wire_encode(&wire, decoded.data, decoded.len));
    assert(!snag_write_full(fd, wire.data, wire.len));
    assert(!snag_binary_batch_read(fd, tail.end, &after, &scratch, &batch, &before));
    assert(before.next_seq == 18u);
    assert(!snag_binary_batch_previous(fd, &tail, &scratch, &batch, &before));
    assert(!memcmp(&before, &after, sizeof(before)));

    /* A single event may exceed the aggregate target; incompressible events
     * retain raw framing. Both paths preserve payload bytes. */
    records[0].size = 2u * 1024u * 1024u;
    snag_buf_reset(&decoded);
    snag_buf_reset(&wire);
    assert(!snag_binary_batch_encode(&decoded, &initial, records, 1u, 0u, &tail));
    assert(!snag_binary_batch_pack(&wire, &decoded, &initial, &tail));
    assert(wire.len < 4096u);
    assert(!snag_truncate(fd, sizeof(header)) && snag_seek(fd, sizeof(header), SEEK_SET) >= 0);
    assert(!snag_write_full(fd, wire.data, wire.len));
    assert(!snag_binary_batch_read(fd, tail.end, &initial, &scratch, &batch, &before));
    assert(batch.size == decoded.len && !memcmp(batch.data, decoded.data, decoded.len));
    uint32_t random = 1u;
    for (size_t i = 0u; i < 32768u; ++i) {
        random ^= random << 13u;
        random ^= random >> 17u;
        random ^= random << 5u;
        payload[i] = (unsigned char)random;
    }
    records[0].size = 32768u;
    snag_buf_reset(&decoded);
    snag_buf_reset(&wire);
    assert(!snag_binary_batch_encode(&decoded, &initial, records, 1u, 0u, &tail));
    assert(!snag_binary_batch_pack(&wire, &decoded, &initial, &tail));
    assert(!memcmp(decoded.data + 72u, "\0\0\0\0\0\0\0\0", 8u));
    assert(!snag_truncate(fd, sizeof(header)) && snag_seek(fd, sizeof(header), SEEK_SET) >= 0);
    assert(!snag_write_full(fd, wire.data, wire.len));
    assert(!snag_binary_batch_read(fd, tail.end, &initial, &scratch, &batch, &before));
    assert(!memcmp(batch.data, decoded.data, decoded.len));
    assert(!close(fd));
    free(original);
    free(payload);
    snag_buf_free(&decoded);
    snag_buf_free(&wire);
    snag_buf_free(&scratch);
}
