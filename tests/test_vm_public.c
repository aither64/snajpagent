/* SPDX-License-Identifier: GPL-2.0-only */
#include "vm_public.h"
#include "history_view.h"
#include "vm_source.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char response[] = "0123456789abcdef0123456789abcdef";
static const char *secret_values[] = {"sk-testing-a-secret"};
static const struct snag_wire_secrets secrets = {.values = secret_values, .count = 1u};

static json_t *
public_item(const char *local, const char *text)
{
    return json_pack("{s:s,s:s,s:s,s:s}", "kind", "assistant", "phase", "commentary",
        "local_item_id", local, "text", text);
}

static void
append_event(json_t *events, const char *type, json_t *data)
{
    uint64_t seq = json_array_size(events) + 1u;
    char error[256] = "";
    char *filtered = snag_history_event_data(seq, type, data, &secrets, error, sizeof(error));
    assert(filtered);
    json_error_t parse;
    json_t *value = json_loads(filtered, 0u, &parse);
    free(filtered);
    assert(value);
    json_t *event = json_pack("{s:I,s:s,s:o}", "seq", (json_int_t)seq, "type", type, "data", value);
    assert(event && snag_vm_public_source_bytes(event, data) == 0);
    assert(json_array_append_new(events, event) == 0);
    json_decref(data);
}

static void
output(json_t *events, uint64_t ordinal, uint64_t offset, const char *text)
{
    append_event(events, "response_output", json_pack("{s:s,s:I,s:I,s:o}",
        "response_id", response, "index", (json_int_t)ordinal, "offset", (json_int_t)offset,
        "item", public_item("streaming-local-id", text)));
}

static json_t *
project(json_t *events)
{
    char error[256] = "";
    json_t *blocks = snag_vm_public_blocks(events, &secrets, error, sizeof(error));
    if (!blocks) (void)fprintf(stderr, "%s\n", error);
    assert(blocks);
    return blocks;
}

static void
expect_preview(const struct snag_vm_preview *preview, const char *want)
{
    struct snag_buf text = {.max = SNAG_VM_PREVIEW_BYTES};
    bool clipped = true;
    assert(!snag_vm_preview_snapshot(preview, &text, &clipped));
    assert(!clipped && text.len == strlen(want) && !memcmp(text.data, want, text.len));
    snag_buf_free(&text);
}

static void
test_terminal_protection_group(void)
{
    json_t *items = json_array();
    assert(items && !json_array_append_new(items, public_item("first", "sk-testing-a-secret")));
    json_t *terminal = json_pack("{s:s,s:o}", "response_id", response, "items", items);
    assert(terminal);
    json_t *rows = snag_vm_terminal_rows(terminal, &secrets, snag_monotonic_ms() + 5000u);
    assert(json_array_size(rows) == 1u);
    assert(!strcmp(snag_json_string(json_array_get(rows, 0u), "text"), "<redacted:secret>"));
    json_decref(rows);

    const char *recreated_values[] = {"?"};
    struct snag_wire_secrets recreated = {.values = recreated_values, .count = 1u};
    assert(!json_array_append_new(items, public_item("second", "\033")));
    assert(!snag_vm_terminal_rows(terminal, &recreated, snag_monotonic_ms() + 5000u));

    assert(!json_array_clear(items));
    /* Whole-group acceptance still needs a live deadline when no row was visited. */
    assert(!snag_vm_terminal_rows(terminal, &secrets, snag_monotonic_ms()));
    struct snag_buf preview = {.max = SNAG_VM_PREVIEW_BYTES};
    assert(snag_vm_terminal_preview(&preview, "", 0u, &secrets, 0u) < 0 &&
        errno == ETIMEDOUT);
    snag_buf_free(&preview);
    json_decref(terminal);
}

static void
test_stream_preview(void)
{
    struct snag_vm_preview preview = {0};
    const char *literals[] = {"test-literal", "test-literal-long", "😀 fixture"};
    struct snag_wire_secrets protected = {.values = literals, .count = 3u};
    const char first[] = "Start\033 test-literal";
    const char second[] = "-long and 😀";
    const char third[] = " fixture done";
    assert(!snag_vm_preview_append(&preview, first, sizeof(first) - 1u, &protected, 0u));
    expect_preview(&preview, "Start? <redacted:secret>");
    assert(!snag_vm_preview_append(&preview, second, sizeof(second) - 1u, &protected, 0u));
    expect_preview(&preview, "Start? <redacted:secret> and <redacted:secret>");
    assert(!snag_vm_preview_append(&preview, third, sizeof(third) - 1u, &protected, 0u));
    expect_preview(&preview, "Start? <redacted:secret> and <redacted:secret> done");
    snag_vm_preview_close(&preview);

    assert(!snag_vm_preview_append(&preview, "test-lit", 8u, &protected, 0u));
    expect_preview(&preview, "<redacted:secret>");
    assert(!snag_vm_preview_append(&preview, "eralish", 7u, &protected, 0u));
    expect_preview(&preview, "<redacted:secret>ish");
    snag_vm_preview_close(&preview);

    const char marker[] = "\n[preview truncated]";
    char raw[SNAG_VM_PREVIEW_BYTES + 1u];
    memset(raw, 'z', sizeof(raw));
    /* A three-byte scalar begins one byte before the preview cut. */
    memcpy(raw + SNAG_VM_PREVIEW_BYTES - sizeof(marker), "✓", 3u);
    assert(!snag_vm_preview_append(&preview, raw, sizeof(raw), &protected, 0u));
    struct snag_buf text = {.max = SNAG_VM_PREVIEW_BYTES};
    bool clipped = false;
    assert(!snag_vm_preview_snapshot(&preview, &text, &clipped));
    assert(clipped && text.len == SNAG_VM_PREVIEW_BYTES - 1u);
    assert(snag_utf8_valid(text.data, text.len, true));
    assert(!memcmp(text.data + text.len - sizeof(marker) + 1u, marker, sizeof(marker) - 1u));
    assert(!snag_vm_preview_append(&preview, "ignored", 7u, &protected, 0u));
    assert(preview.carry.len == 0u && preview.text.len == text.len);
    snag_buf_free(&text);
    snag_vm_preview_close(&preview);
}

static void
test_stream_rescan(void)
{
    struct snag_vm_preview preview = {0};
    const char *values[] = {"?guard", "fixture-key", "<redacted:secret>"};
    struct snag_wire_secrets literals = {.values = values, .count = 3u};
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    assert(!snag_vm_preview_append(&preview, "\033gua", 4u, &literals, deadline));
    assert(!snag_vm_preview_rescan(&preview.text, &literals, deadline));
    assert(!snag_vm_preview_append(&preview, "rd", 2u, &literals, deadline));
    assert(snag_vm_preview_rescan(&preview.text, &literals, deadline) < 0 && errno == EINVAL);
    snag_vm_preview_close(&preview);

    assert(!snag_vm_preview_append(&preview, "fixture-key ", 12u, &literals, deadline));
    assert(snag_vm_preview_rescan(&preview.text, &literals, deadline) < 0 && errno == EINVAL);
    snag_vm_preview_close(&preview);

    assert(snag_vm_preview_rescan(&preview.text, &literals, snag_monotonic_ms()) < 0 &&
        errno == ETIMEDOUT);
}

int
main(void)
{
    test_stream_preview();
    test_stream_rescan();
    test_terminal_protection_group();
    json_t *events = json_array();
    assert(events);
    output(events, 0u, 0u, "hello ");
    output(events, 0u, 6u, "world");
    json_t *blocks = project(events);
    assert(json_array_size(blocks) == 1u);
    const json_t *block = json_array_get(blocks, 0u);
    assert(!strcmp(snag_json_string(block, "text"), "hello world"));
    char key[64];
    assert(snag_strcpy(key, sizeof(key), snag_json_string(block, "key")));
    json_decref(blocks);
    json_t *items = json_array();
    assert(items && json_array_append_new(items, json_pack("{s:s}", "kind", "tool_call")) == 0);
    assert(json_array_append_new(items, public_item("different-final-id", "hello world!")) == 0);
    append_event(events, "response_completed", json_pack("{s:s,s:o,s:s}", "response_id", response,
        "items", items, "continuation", "private-provider-state"));
    blocks = project(events);
    assert(json_array_size(blocks) == 1u);
    block = json_array_get(blocks, 0u);
    assert(!strcmp(snag_json_string(block, "key"), key));
    assert(!strcmp(snag_json_string(block, "text"), "hello world!"));
    assert(!strcmp(snag_json_string(block, "state"), "complete"));
    assert(json_integer_value(json_object_get(block, "seq")) == 1);
    assert(json_integer_value(json_object_get(block, "last_seq")) == 3);
    char *dump = json_dumps(blocks, JSON_COMPACT);
    assert(dump && !strstr(dump, "private-provider-state"));
    free(dump);
    json_decref(blocks);
    json_array_clear(events);
    output(events, 0u, 0u, "sk-testing-");
    blocks = project(events);
    assert(!strcmp(snag_json_string(json_array_get(blocks, 0u), "text"), "<redacted:secret>"));
    json_decref(blocks);
    output(events, 0u, 11u, "a-secret");
    blocks = project(events);
    assert(!strcmp(snag_json_string(json_array_get(blocks, 0u), "text"), "<redacted:secret>"));
    json_decref(blocks);
    json_array_clear(events);
    output(events, 0u, 0u, "sk-testing-a-secret");
    output(events, 0u, strlen(secret_values[0]), " done");
    blocks = project(events);
    block = json_array_get(blocks, 0u);
    assert(!strcmp(snag_json_string(block, "text"), "<redacted:secret> done"));
    assert(json_integer_value(json_object_get(block, "source_end")) ==
        (json_int_t)strlen("sk-testing-a-secret done"));
    json_decref(blocks);
    json_array_clear(events);
    output(events, 0u, 20u, "continued");
    blocks = project(events);
    block = json_array_get(blocks, 0u);
    assert(json_integer_value(json_object_get(block, "source_begin")) == 20);
    assert(snag_vm_source_position(block, 3u, true) == 23u);
    assert(snag_vm_source_position(block, 23u, false) == 3u);
    json_decref(blocks);
    output(events, 0u, 99u, "gap");
    char error[256] = "";
    assert(!snag_vm_public_blocks(events, &secrets, error, sizeof(error)) && errno == EINVAL);
    json_array_clear(events);
    output(events, 0u, 0u, "visible before error");
    append_event(events, "response_failed", json_pack("{s:s,s:[]}",
        "response_id", response, "partial_public"));
    blocks = project(events);
    block = json_array_get(blocks, 0u);
    assert(!strcmp(snag_json_string(block, "text"), "visible before error"));
    assert(!strcmp(snag_json_string(block, "state"), "unconfirmed"));
    json_decref(blocks);
    json_array_clear(events);
    output(events, 0u, 0u, "partial");
    append_event(events, "response_interrupted", json_pack("{s:s,s:[o]}",
        "response_id", response, "partial_public", public_item("partial-id", "partial")));
    blocks = project(events);
    assert(json_array_size(blocks) == 1u &&
        !strcmp(snag_json_string(json_array_get(blocks, 0u), "state"), "interrupted"));
    json_decref(blocks);
    assert(json_array_append(events, json_array_get(events, 0u)) == 0);
    assert(!snag_vm_public_blocks(events, &secrets, error, sizeof(error)) && errno == EINVAL);
    json_array_clear(events);
    output(events, 0u, 11u, "a-secret and sk-testing-");
    blocks = project(events);
    assert(!strcmp(snag_json_string(json_array_get(blocks, 0u), "text"),
        "<redacted:secret> and <redacted:secret>"));
    block = json_array_get(blocks, 0u);
    assert(snag_vm_source_position(block, 0u, true) == 11u);
    assert(snag_vm_source_position(block, 16u, true) == 11u);
    assert(snag_vm_source_position(block, 17u, true) == 19u);
    assert(snag_vm_source_position(block, 19u, false) == 17u);
    json_decref(blocks);
    append_event(events, "response_failed", json_pack("{s:s,s:[]}",
        "response_id", response, "partial_public"));
    blocks = project(events);
    assert(!strcmp(snag_json_string(json_array_get(blocks, 0u), "text"),
        "<redacted:secret> and <redacted:secret>"));
    json_decref(blocks);
    json_decref(events);
    puts("test_vm_public: ok");
    return 0;
}
