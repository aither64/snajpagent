/* SPDX-License-Identifier: GPL-2.0-only */
#include "config.h"
#include "base.h"
#include "snajpagent.h"
#include "rules.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool prompt_buffer_probe;
static size_t prompt_heap_buffers;

static void
config_buf_free(struct snag_buf *buf)
{
    if (prompt_buffer_probe && buf->data) ++prompt_heap_buffers;
    snag_buf_free(buf);
}

/* Inspect the actual expansion's scratch lifetime without replacing its allocator. */
#define snag_buf_free config_buf_free
#include "../src/config.c"
#undef snag_buf_free

static void
write_bytes(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, data, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

static void
load_config(struct snag_config *config, const char *path, const char *dotdir)
{
    char error[256] = {0};
    snag_config_init(config);
    int rc = snag_config_load(config, path, dotdir, error, sizeof(error));
    if (rc != 0) fprintf(stderr, "config fixture %s: %s\n", path ? path : dotdir, error);
    assert(rc == 0);
}

static void
expect_invalid(const char *path)
{
    struct snag_config config;
    char error[256];

    snag_config_init(&config);
    error[0] = '\0';
    assert(snag_config_load(&config, path, NULL, error, sizeof(error)) < 0);
    assert(error[0] != '\0');
    snag_config_free(&config);
}

static void
test_top_settings(const char *path)
{
    const struct snag_top_settings expected = {.delay_ms = 375u, .sort = 4u,
        .visible = 254u, .color = 2u, .extra_width = -1, .reverse = true,
        .highlight = true, .commands = true, .fields = "10234567"};
    struct snag_top_settings restored = {0};
    char error[256] = "";
    const char spaced[] = "[ top ]\nsort=2\ncommands=true\n";
    write_bytes(path, spaced, sizeof(spaced) - 1u);
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    assert(restored.sort == 2u && restored.commands);
    const char original[] = "# preserve\n[terminal]\nclipboard = off\n";
    write_bytes(path, original, sizeof(original) - 1u);
    assert(snag_config_save_top(path, &expected, error, sizeof(error)) == 0);
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    assert(restored.delay_ms == 375u && restored.sort == 4u && restored.visible == 254u &&
        restored.color == 2u && restored.extra_width == -1 && restored.reverse &&
        restored.highlight && restored.commands && !strcmp(restored.fields, "10234567"));
    struct snag_config config;
    load_config(&config, path, NULL);
    assert(config.terminal_clipboard == SNAG_CLIP_OFF);
    snag_config_free(&config);
    const char legacy[] = "[top]\nfields=102345678\nsort=8\nvisible=384\n";
    write_bytes(path, legacy, sizeof(legacy) - 1u);
    restored = expected;
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    assert(restored.sort == 7u && restored.visible == 128u &&
        !strcmp(restored.fields, "10234567"));
    const char removed[] = "[top]\nfields=012345678\nsort=7\nvisible=128\n";
    write_bytes(path, removed, sizeof(removed) - 1u);
    restored = expected;
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    assert(restored.sort == 5u && restored.visible == 255u);
    const char layout_only[] = "[top]\nfields=012345678\n";
    write_bytes(path, layout_only, sizeof(layout_only) - 1u);
    restored = (struct snag_top_settings){.sort = 5u, .visible = 255u};
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    assert(restored.sort == 5u && restored.visible == 255u);
    const char *invalid[] = {"delay_ms=199", "sort=-1", "sort=9", "sort=2147483648",
        "visible=0", "color=3",
        "extra_width=2147483648", "reverse=yes", "highlight=1", "commands=on", "fields=001234567",
        "unknown=1", "sort=1\nsort=2", "sort=1\n[top]\nsort=2"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char text[256];
        int n = snprintf(text, sizeof(text), "[top]\n%s\n", invalid[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        assert(snag_config_top(path, &restored, error, sizeof(error)) < 0 && *error);
        expect_invalid(path);
    }
    assert(unlink(path) == 0);
    assert(snag_config_save_top(path, &expected, error, sizeof(error)) == 0);
    assert(snag_config_top(path, &restored, error, sizeof(error)) == 0);
    struct stat st;
    assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
}

static void
test_clipboard_setting(const char *path)
{
    const char *names[] = {"native", "osc52", "off"};
    for (size_t i = 0u; i < 3u; ++i) {
        char text[128], directory[128], error[256] = "";
        int n = snprintf(text, sizeof(text), "[terminal]\nclipboard = %s\n", names[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        struct snag_config config;
        load_config(&config, path, NULL);
        assert(config.terminal_clipboard == (enum snag_clipboard_policy)i);
        snag_config_free(&config);
        enum snag_clipboard_policy policy;
        assert(snag_config_terminal(
                   path, NULL, directory, sizeof(directory), &policy, error, sizeof(error)) == 0);
        assert(policy == (enum snag_clipboard_policy)i && !strcmp(directory, "~/Downloads"));
    }
    const char *invalid[] = {
        "[terminal]\nclipboard=auto\n", "[terminal]\nclipboard=off\nclipboard=native\n"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        write_bytes(path, invalid[i], strlen(invalid[i]));
        expect_invalid(path);
        char directory[128], error[256] = "";
        enum snag_clipboard_policy policy;
        assert(snag_config_terminal(
                   path, NULL, directory, sizeof(directory), &policy, error, sizeof(error)) < 0 &&
               *error);
    }
    const char *isolated = "[provider incomplete]\nnot an agent setting\n"
                           "[terminal]\ndownload_dir=~/Incoming\n";
    write_bytes(path, isolated, strlen(isolated));
    char directory[128], error[256] = "";
    enum snag_clipboard_policy policy;
    assert(snag_config_terminal(
               path, NULL, directory, sizeof(directory), &policy, error, sizeof(error)) == 0);
    assert(policy == SNAG_CLIP_NATIVE && !strcmp(directory, "~/Incoming"));
}

static void
test_model_change_setting(const char *path)
{
    struct snag_config config;
    const char *values[] = {"false", "true"};
    for (size_t i = 0u; i < 2u; ++i) {
        char text[128];
        int n = snprintf(text, sizeof(text), "[agent]\nallow_model_change=%s\n", values[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        load_config(&config, path, NULL);
        assert(config.allow_model_change == (i != 0u));
        snag_config_free(&config);
    }
    const char *invalid = "[agent]\nallow_model_change=maybe\n";
    write_bytes(path, invalid, strlen(invalid));
    expect_invalid(path);
}

static void
test_model_steering(const char *path)
{
    struct snag_config config;
    const struct snag_model_limit_config *entry;
    char error[256] = {0};
    const char *valid = "[provider p]\n"
                        "[model-limit p/m]\nsteering = all\n"
                        "[model-limit p/other]\nsteering=mentions\n"
                        "[model-limit p]\ncontext_window_tokens=1000\n"
                        "[model-limit p/m*]\nmax_input_tokens=500\n";
    const char *invalid[] = {"sometimes", "ALL", "Mentions"};

    write_bytes(path, valid, strlen(valid));
    load_config(&config, path, NULL);
    entry = snag_config_model_limit_exact(&config, "p", "m");
    assert(entry && !strcmp(entry->steering, "all"));
    entry = snag_config_model_limit_exact(&config, "p", "other");
    assert(entry && !strcmp(entry->steering, "mentions"));
    /* Exact-entry only: provider-wide and pattern entries do not contribute. */
    assert(!snag_config_model_limit_exact(&config, "p", "third"));
    assert(!snag_config_model_limit_exact(&config, "p", "match"));
    assert(!snag_config_model_limit_exact(&config, "other", "m"));
    snag_config_free(&config);
    /* The save path preserves the field through the file text. */
    assert(snag_config_save_model(path, false, "p", "m", "max", error, sizeof(error)) == 0);
    load_config(&config, path, NULL);
    entry = snag_config_model_limit_exact(&config, "p", "m");
    assert(entry && !strcmp(entry->steering, "all"));
    snag_config_free(&config);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char text[512];
        int n = snprintf(
            text, sizeof(text), "[provider p]\n[model-limit p/m]\nsteering=%s\n", invalid[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        expect_invalid(path);
    }
}

static void
test_configured_efforts(const char *path)
{
    struct snag_config config;
    struct snag_model_limit_config resolved;
    const struct snag_model_limit_config *sources[3];
    char error[256] = {0};
    const char *valid = "[provider p]\n[model-limit p/m]\n"
                        "reasoning_efforts = [\"none\", \"low\", \"high\", \"max\"]\n"
                        "[model-limit p]\nreasoning_efforts=[\"broad\"]\n"
                        "[model-limit p/m*]\nreasoning_efforts=[\"pattern\"]\n";
    const char *invalid[] = {"[]", "null", "{}", "[1]", "[\"\"]", "[\"high\",\"high\"]",
        "[\"low\",]", "[\"a\\u0000b\"]", "[\"bad\\nvalue\"]", "[\"a/b\"]", "[\" low\"]",
        "[\"low\"]\nreasoning_efforts=[\"max\"]"};
    write_bytes(path, valid, strlen(valid));
    load_config(&config, path, NULL);
    assert(!snag_config_resolve_limits(&config, "p", "m", &resolved, sources));
    assert(!sources[0] && !sources[1] && !sources[2]); /* Efforts are not capacity facts. */
    assert(json_array_size(resolved.reasoning_efforts) == 4u);
    assert(!strcmp(json_string_value(json_array_get(resolved.reasoning_efforts, 3u)), "max"));
    (void)snag_config_resolve_limits(&config, "p", "match", &resolved, NULL);
    assert(!strcmp(json_string_value(json_array_get(resolved.reasoning_efforts, 0u)), "pattern"));
    (void)snag_config_resolve_limits(&config, "p", "other", &resolved, NULL);
    assert(!strcmp(json_string_value(json_array_get(resolved.reasoning_efforts, 0u)), "broad"));
    (void)snag_config_resolve_limits(&config, "other", "m", &resolved, NULL);
    assert(!resolved.reasoning_efforts);
    snag_config_free(&config);
    assert(snag_config_save_model(path, false, "p", "m", "max", error, sizeof(error)) == 0);
    load_config(&config, path, NULL);
    assert(!strcmp(config.reasoning_effort, "max"));
    assert(json_array_size(config.model_limits[0].reasoning_efforts) == 4u);
    snag_config_free(&config);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char text[512];
        int n = snprintf(text, sizeof(text),
            "[provider p]\n[model-limit p/m]\nreasoning_efforts=%s\n", invalid[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        expect_invalid(path);
    }
    for (size_t count = 32u; count <= 64u; count += 32u) {
        char text[4096];
        size_t used = (size_t)snprintf(
            text, sizeof(text), "[provider p]\n[model-limit p/m]\nreasoning_efforts=[");
        for (size_t i = 0; i < count; ++i)
            used += (size_t)snprintf(
                text + used, sizeof(text) - used, "%s\"effort-%zu\"", i ? "," : "", i);
        used += (size_t)snprintf(text + used, sizeof(text) - used, "]\n");
        write_bytes(path, text, used);
        load_config(&config, path, NULL);
        assert(json_array_size(config.model_limits[0].reasoning_efforts) == count);
        snag_config_free(&config);
    }
    for (size_t len = SNAG_CONFIG_EFFORT_MAX - 1u; len <= SNAG_CONFIG_EFFORT_MAX; ++len) {
        char text[512], effort[SNAG_CONFIG_EFFORT_MAX + 1u];
        memset(effort, 'x', len);
        effort[len] = '\0';
        int n = snprintf(text, sizeof(text),
            "[provider p]\n[model-limit p/m]\nreasoning_efforts=[\"%s\"]\n", effort);
        write_bytes(path, text, (size_t)n);
        if (len < SNAG_CONFIG_EFFORT_MAX) {
            load_config(&config, path, NULL);
            snag_config_free(&config);
        } else
            expect_invalid(path);
    }
}

static void
test_output_units(const char *path)
{
    const char *model_keys[] = {"tool_output_bytes", "max_output_tokens"};
    const char *display_keys[] = {"display_output_bytes", "max_output_bytes"};
    struct snag_config config;
    struct snag_execution_config execution;
    char text[512], error[256];

    for (size_t model = 0u; model < 2u; ++model) {
        for (size_t display = 0u; display < 2u; ++display) {
            int n = snprintf(text, sizeof(text),
                "[tool]\n%s=7000\n%s=123\n[provider p]\n"
                "[model-limit p/m]\ntool_output_bytes=9000\n",
                model_keys[model], display_keys[display]);
            assert(n > 0 && (size_t)n < sizeof(text));
            write_bytes(path, text, (size_t)n);
            load_config(&config, path, NULL);
            assert(config.tool_output_bytes == (model ? 28000u : 7000u) &&
                config.display_output_bytes == 123u);
            assert(!snag_config_resolve_execution(
                &config, "p", "other", &execution, error, sizeof(error)));
            assert(execution.tool_output_bytes == (model ? 28000u : 7000u));
            assert(!snag_config_resolve_execution(
                &config, "p", "m", &execution, error, sizeof(error)));
            assert(execution.tool_output_bytes == 9000u);
            snag_config_free(&config);
        }
    }
    const char *invalid[] = {
        "tool_output_bytes=0\n", "tool_output_bytes=4000000001\n",
        "display_output_bytes=4294967296\n",
        "tool_output_bytes=100\nmax_output_tokens=100\n",
        "max_output_tokens=100\ntool_output_bytes=200\n",
        "display_output_bytes=100\nmax_output_bytes=100\n",
        "max_output_bytes=100\ndisplay_output_bytes=200\n"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int n = snprintf(text, sizeof(text), "[tool]\n%s", invalid[i]);
        assert(n > 0 && (size_t)n < sizeof(text));
        write_bytes(path, text, (size_t)n);
        expect_invalid(path);
    }
    const char unlimited[] = "[tool]\ntool_output_bytes=4000000000\ndisplay_output_bytes=0\n";
    write_bytes(path, unlimited, sizeof(unlimited) - 1u);
    load_config(&config, path, NULL);
    assert(config.tool_output_bytes == 4000000000u && config.display_output_bytes == 0u);
    snag_config_free(&config);
}

static void
test_approximate_output_tokens(const char *path)
{
    struct snag_config config;
    struct snag_execution_config execution;
    char error[256];
    const char valid[] = "[tool]\ntool_output_approx_tokens=3000\n[provider p]\n"
                         "[model-limit p/m]\ntool_output_approx_tokens=1000\n"
                         "max_output_tokens=16000\n";
    write_bytes(path, valid, sizeof(valid) - 1u);
    load_config(&config, path, NULL);
    assert(config.tool_output_bytes == 12000u);
    assert(!snag_config_resolve_execution(&config, "p", "m", &execution, error, sizeof(error)));
    assert(execution.tool_output_bytes == 4000u);
    struct snag_token_calibration density = {3000u, 2000u, 1u};
    snag_execution_calibrate(&execution, density);
    assert(execution.tool_output_bytes == 1500u);
    assert(execution.tool_output_approx_tokens == 1000u);
    assert(config.tool_output_bytes == 12000u); /* no mutation of shared defaults */
    assert(!snag_config_resolve_execution(&config, "p", "other", &execution, error, sizeof(error)));
    snag_execution_calibrate(&execution, density);
    assert(execution.tool_output_bytes == 4500u);
    assert(config.model_limits[0].max_output_tokens == 16000u);
    snag_config_free(&config);

    const char maximum[] = "[tool]\ntool_output_approx_tokens=1000000000\n";
    write_bytes(path, maximum, sizeof(maximum) - 1u);
    load_config(&config, path, NULL);
    assert(config.tool_output_bytes == 4000000000u);
    snag_config_free(&config);

    const char *invalid[] = {"[tool]\ntool_output_approx_tokens=0\n",
        "[tool]\ntool_output_approx_tokens=4000000001\n",
        "[tool]\ntool_output_approx_tokens=1\ntool_output_bytes=4\n",
        "[tool]\ntool_output_bytes=4\ntool_output_approx_tokens=1\n",
        "[tool]\nmax_output_tokens=4\ntool_output_approx_tokens=1\n",
        "[tool]\ntool_output_approx_tokens=1\nmax_output_tokens=4\n",
        "[provider p]\n[model-limit p/m]\ntool_output_bytes=4\ntool_output_approx_tokens=1\n",
        "[provider p]\n[model-limit p/m]\ntool_output_approx_tokens=1\ntool_output_bytes=4\n"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        write_bytes(path, invalid[i], strlen(invalid[i]));
        expect_invalid(path);
    }
}

static void
test_model_execution(const char *path)
{
    struct snag_config config;
    struct snag_execution_config execution;
    char error[256] = {0};
    static const char valid[] = "[tool]\n"
                                "default_yield_ms=10\nmax_wait_ms=100\nmax_parallel_commands=1\n"
                                "default_timeout_ms=20\nmax_timeout_ms=200\nmax_output_tokens=300\n"
                                "output_cache_bytes=400\n"
                                "[provider p]\n"
                                "[model-limit p]\n"
                                "default_yield_ms=100\nmax_wait_ms=1000\nmax_parallel_commands=2\n"
                                "default_timeout_ms=2000\nmax_timeout_ms=5000\n"
                                "tool_output_bytes=700\noutput_cache_bytes=800\n"
                                "[model-limit p/m*]\n"
                                "default_yield_ms=200\nmax_wait_ms=2000\nmax_parallel_commands=3\n"
                                "max_timeout_ms=6000\ntool_output_bytes=900\n"
                                "[model-limit p/model]\n"
                                "default_yield_ms=300\nmax_parallel_commands=4\n"
                                "default_timeout_ms=3000\noutput_cache_bytes=1000\n";
    static const char *const invalid[] = {
        "[provider p]\n[model-limit p/m]\ndefault_yield_ms=2\nmax_wait_ms=1\n",
        "[provider p]\n[model-limit p/m]\ndefault_timeout_ms=2\nmax_timeout_ms=1\n",
        "[provider p]\n[model-limit p/m]\ntool_output_bytes=0\n",
        "[provider p]\n[model-limit p/m]\noutput_cache_bytes=67108865\n"};

    write_bytes(path, valid, sizeof(valid) - 1u);
    load_config(&config, path, NULL);
    assert(snag_config_resolve_execution(&config, "p", "other", &execution, error, sizeof(error)) ==
           0);
    assert(execution.default_yield_ms == 100u && execution.max_wait_ms == 1000u);
    assert(execution.max_parallel_commands == 2u);
    assert(execution.default_timeout_ms == 2000u && execution.max_timeout_ms == 5000u);
    assert(execution.tool_output_bytes == 700u && execution.output_cache_bytes == 800u);

    assert(snag_config_resolve_execution(&config, "p", "match", &execution, error, sizeof(error)) ==
           0);
    assert(execution.default_yield_ms == 200u && execution.max_wait_ms == 2000u);
    assert(execution.max_parallel_commands == 3u);
    assert(execution.default_timeout_ms == 2000u && execution.max_timeout_ms == 6000u);
    assert(execution.tool_output_bytes == 900u && execution.output_cache_bytes == 800u);

    assert(snag_config_resolve_execution(&config, "p", "model", &execution, error, sizeof(error)) ==
           0);
    assert(execution.default_yield_ms == 300u && execution.max_wait_ms == 2000u);
    assert(execution.max_parallel_commands == 4u);
    assert(execution.default_timeout_ms == 3000u && execution.max_timeout_ms == 6000u);
    assert(execution.tool_output_bytes == 900u && execution.output_cache_bytes == 1000u);

    assert(snag_config_resolve_execution(
               &config, "other", "model", &execution, error, sizeof(error)) == 0);
    assert(execution.default_yield_ms == 10u && execution.max_wait_ms == 100u);
    assert(execution.max_parallel_commands == 1u);
    assert(execution.default_timeout_ms == 20u && execution.max_timeout_ms == 200u);
    assert(execution.tool_output_bytes == 1200u && execution.output_cache_bytes == 400u);
    snag_config_free(&config);

    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        write_bytes(path, invalid[i], strlen(invalid[i]));
        expect_invalid(path);
    }
}

static void
expect_ui(const char *path, const char *key, const char *value, bool valid)
{
    struct snag_config config;
    char data[512], error[256] = {0};
    int n = snprintf(data, sizeof(data), "[ui]\n%s=%s\n", key, value);

    assert(n > 0 && (size_t)n < sizeof(data));
    write_bytes(path, data, (size_t)n);
    snag_config_init(&config);
    assert((snag_config_load(&config, path, NULL, error, sizeof(error)) == 0) == valid);
    if (!valid) assert(error[0]);
    snag_config_free(&config);
}

static uint32_t *
numeric_target(struct snag_config *config, unsigned int target)
{
    if (target == 0u) return &config->providers[0].auto_compact_input_tokens;
    if (target == 1u) return &config->max_parallel_commands;
    if (target == 2u) return &config->max_wait_ms;
    if (target == 3u) return &config->max_turn_retries;
    if (target == 6u) return &config->max_turn_retries_overloaded;
    if (target == 7u) return &config->max_turn_retries_overlimit;
    if (target == 4u) return &config->default_yield_ms;
    return &config->output_cache_bytes;
}

static void
test_numeric_settings(const char *path)
{
    struct snag_config config;
    const struct {
        const char *format, *duplicate, *values[11];
        unsigned int target;
        uint32_t initial;
        size_t first, end, count, capacity;
    } cases[] = {{"[provider first]\nauto_compact_input_tokens=%s\n[provider second]\n", NULL,
                     {"auto", "0", "1", "120000", "4000000", "4000001", "4294967295", "-1", "90%",
                         "automatic", "auto\nauto_compact_input_tokens=1"},
                     0u, SNAG_CONFIG_COMPACT_AUTO, 0u, 5u, 11u, 256u},
        {"[tool]\nmax_parallel_commands=%s\n[provider openai]\nparallel_tool_calls=false\n",
            "[tool]\nmax_parallel_commands=4\nmax_parallel_commands=2\n",
            {"0", "1", "4", "32", "33", "4294967295", "4294967296", "-1", "no"}, 1u, 4u, 1u, 6u, 9u,
            128u},
        {"[tool]\nmax_wait_ms=%s\n", "[tool]\nmax_wait_ms=1\nmax_wait_ms=2\n",
            {"1", "60000", "4294967295", "0", "-1", "4294967296", "never"}, 2u, 60000u, 0u, 3u, 7u,
            96u},
        {"[agent]\nmax_turn_retries=%s\n", "[agent]\nmax_turn_retries=3\nmax_turn_retries=0\n",
            {"0", "1", "3", "17", "4294967295", "4294967296", "-1", "3.5", "never"}, 3u, 5u, 0u, 5u,
            9u, 96u},
        {"[agent]\nmax_turn_retries_overloaded=%s\n", NULL,
            {"0", "1", "4294967295", "4294967296", "-1", "never"}, 6u, 0u, 0u, 3u, 6u, 96u},
        {"[agent]\nmax_turn_retries_overlimit=%s\n", NULL,
            {"0", "1", "4294967295", "4294967296", "-1", "never"}, 7u, 0u, 0u, 3u, 6u, 96u},
        {"[tool]\nmax_wait_ms=4294967295\ndefault_yield_ms=%s\n", NULL,
            {"0", "1000", "600000", "4294967295", "4294967296", "-1", "never"}, 4u, 10000u, 0u, 4u,
            7u, 128u},
        {"[tool]\noutput_cache_bytes=%s\n", NULL,
            {"0", "1", "1048576", "67108864", "67108865", "4294967295", "-1", "never"}, 5u,
            1048576u, 0u, 4u, 8u, 96u}};
    for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        for (size_t i = 0u; i < cases[c].count; ++i) {
            char text[256], error[256] = {0};
            uint32_t *value;
            size_t capacity = cases[c].capacity;
            int n = snprintf(text, capacity, cases[c].format, cases[c].values[i]);
            assert(n > 0 && (size_t)n < capacity);
            write_bytes(path, text, (size_t)n);
            snag_config_init(&config);
            value = numeric_target(&config, cases[c].target);
            assert(*value == cases[c].initial);
            bool valid = i >= cases[c].first && i < cases[c].end;
            assert((snag_config_load(&config, path,
                        c == 3u ? (getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp") : NULL, error,
                        sizeof(error)) == 0) == valid);
            if (valid) {
                assert(*value == (!strcmp(cases[c].values[i], "auto")
                                         ? SNAG_CONFIG_COMPACT_AUTO
                                         : (uint32_t)strtoul(cases[c].values[i], NULL, 10)));
                if (c == 0u)
                    assert(
                        config.providers[1].auto_compact_input_tokens == SNAG_CONFIG_COMPACT_AUTO);
                if (c == 1u) assert(!config.providers[0].parallel_tool_calls);
            } else {
                assert(error[0]);
            }
            snag_config_free(&config);
        }
        if (cases[c].duplicate) {
            write_bytes(path, cases[c].duplicate, strlen(cases[c].duplicate));
            expect_invalid(path);
        }
    }
}

static void
test_auth_settings(const char *path)
{
    struct snag_config config;
    struct snag_provider_config provider;
    char error[256] = {0};
    static const char initial[] = "# retain this\n[ui]\ntyping_pause_ms=2\n";
    static const char invalid[] = "[provider default]\nauth=chatgpt\nbase_url=https://other.test\n";
    static const char duplicate[] = "[provider default]\nauth=env\nauth=api_key\n";

    write_bytes(path, invalid, sizeof(invalid) - 1u);
    expect_invalid(path);
    write_bytes(path, duplicate, sizeof(duplicate) - 1u);
    expect_invalid(path);
    write_bytes(path, initial, sizeof(initial) - 1u);
    snag_config_init(&config);
    snag_config_provider_init(&provider, "openrouter");
    strcpy(provider.base_url, "https://openrouter.ai/api/v1");
    provider.auth = SNAG_AUTH_API_KEY;
    provider.native_compaction = false;
    assert(
        snag_config_save_provider(path, false, &provider, NULL, NULL, error, sizeof(error)) == 0);
    assert(snag_config_load(&config, path, NULL, error, sizeof(error)) == 0);
    assert(config.provider_count == 1u);
    assert(strcmp(config.providers[0].name, "openrouter") == 0);
    assert(config.providers[0].auth == SNAG_AUTH_API_KEY);
    assert(config.providers[0].api_key.kind == SNAG_SECRET_NONE);
    assert(!config.providers[0].native_compaction);
    assert(config.typing_pause_ms == 2u);
    snag_config_free(&config);
    provider.auth = SNAG_AUTH_CHATGPT;
    assert(snag_config_validate_provider(&provider, error, sizeof(error)) < 0);
    strcpy(provider.base_url, SNAG_CHATGPT_BASE);
    assert(snag_config_validate_provider(&provider, error, sizeof(error)) == 0);
    assert(snag_config_save_provider(
               path, false, &provider, "chosen/model", "high", error, sizeof(error)) == 0);
    load_config(&config, path, NULL);
    assert(config.provider_count == 1u);
    assert(config.providers[0].auth == SNAG_AUTH_CHATGPT);
    assert(strcmp(config.provider, "openrouter") == 0);
    assert(strcmp(config.model, "chosen/model") == 0);
    snag_config_free(&config);

    /* Meta subscription accepts the versioned and bare API bases. */
    static const char meta_bad[] = "[provider default]\nauth=meta\nbase_url=https://other.test\n";
    static const char meta_bare[] = "[provider default]\nauth=meta\nbase_url=https://api.meta.ai\n";
    write_bytes(path, meta_bad, sizeof(meta_bad) - 1u);
    expect_invalid(path);
    write_bytes(path, meta_bare, sizeof(meta_bare) - 1u);
    load_config(&config, path, NULL);
    assert(config.provider_count == 1u);
    assert(config.providers[0].auth == SNAG_AUTH_META);
    snag_config_free(&config);
    provider.auth = SNAG_AUTH_META;
    strcpy(provider.base_url, SNAG_META_BASE);
    assert(snag_config_validate_provider(&provider, error, sizeof(error)) == 0);
    strcpy(provider.base_url, SNAG_META_BASE_BARE);
    assert(snag_config_validate_provider(&provider, error, sizeof(error)) == 0);
    assert(
        snag_config_save_provider(path, false, &provider, NULL, NULL, error, sizeof(error)) == 0);
    load_config(&config, path, NULL);
    assert(config.providers[0].auth == SNAG_AUTH_META);
    assert(strcmp(config.providers[0].base_url, SNAG_META_BASE_BARE) == 0);
    snag_config_free(&config);

    /* Model edits preserve original bytes, including comments and line endings. */
    static const struct {
        const char *input, *output;
    } edits[] = {{"[agent]\r\n# model = ignored\r\n model \t= old\r\n",
                     "[agent]\r\n# model = ignored\r\nmodel = new\r\nprovider = "
                     "default\nreasoning_effort = high\n"},
        {"[agent]\nprovider=default\nmodel=old\nreasoning_effort=low",
            "[agent]\nprovider = default\nmodel = new\nreasoning_effort = high\n"},
        {"[agent]\n[ui]\n",
            "[agent]\nprovider = default\nmodel = new\nreasoning_effort = high\n[ui]\n"},
        {"[ui]", "[ui]\n[agent]\nprovider = default\nmodel = new\nreasoning_effort = high\n"},
        {"[agent]", "[agent]\nprovider = default\nmodel = new\nreasoning_effort = high\n"}};
    for (size_t i = 0u; i < sizeof(edits) / sizeof(edits[0]); ++i) {
        char input[512], expected[512], actual[512];
        int n = snprintf(input, sizeof(input), "[provider default]\n%s", edits[i].input);
        int want = snprintf(expected, sizeof(expected), "[provider default]\n%s", edits[i].output);
        assert(n > 0 && n < (int)sizeof(input) && want > 0 && want < (int)sizeof(expected));
        write_bytes(path, input, (size_t)n);
        assert(snag_config_save_model(
                   path, false, "default", "new", "high", error, sizeof(error)) == 0);
        int fd = open(path, O_RDONLY);
        assert(fd >= 0 && read(fd, actual, sizeof(actual)) == want && close(fd) == 0);
        assert(memcmp(actual, expected, (size_t)want) == 0);
    }

    /* Both writers must reject the same cross-field errors as loading. */
    const char *invalid_save[] = {invalid,
        "[model-limit default/model]\ncontext_window_tokens=100\nmax_input_tokens=101\n",
        "[model-limit missing/model]\nmax_input_tokens=1\n"};
    for (size_t i = 0u; i < sizeof(invalid_save) / sizeof(invalid_save[0]); ++i) {
        struct stat before, after;
        char bytes[256];
        size_t len = strlen(invalid_save[i]);
        write_bytes(path, invalid_save[i], len);
        assert(stat(path, &before) == 0);
        assert(snag_config_save_model(path, false, "default", "new", "high", error, sizeof(error)) <
               0);
        assert(snag_config_save_provider(path, false, &provider, NULL, NULL, error, sizeof(error)) <
               0);
        assert(stat(path, &after) == 0 && before.st_ino == after.st_ino);
        int fd = open(path, O_RDONLY);
        assert(fd >= 0 && read(fd, bytes, sizeof(bytes)) == (ssize_t)len);
        assert(close(fd) == 0 && memcmp(bytes, invalid_save[i], len) == 0);
    }
}

static void
test_layered_limits_and_secrets(const char *path)
{
    static const char text[] =
        "[model-limit codex-lb/gpt-6-astra]\nmax_output_tokens=16000\n"
        "[model-limit codex-lb]\ncontext_window_tokens=500000\nimage_tokens=700\n"
        "[model-limit "
        "codex-lb/gpt-*]\nmax_input_tokens=450000\nmax_output_tokens=32000\nimage_tokens=800\n"
        "[model-limit codex-lb/gpt-6-*]\nmax_input_tokens=460000\n"
        "[model-limit codex-lb/small*]\nmax_output_tokens=8000\nimage_tokens=850\n"
        "[model-limit codex-lb/small]\ncontext_window_tokens=128000\nimage_tokens=900\n"
        "[model-alias codex-lb/small]\nmodel=gpt-6-astra\n"
        "[model-alias codex-lb/large]\nmodel=gpt-6-astra\n"
        "[provider codex-lb]\napi_key=${CODEX_LB_API_KEY}\n"
        "[provider default]\napi_key=./keys/key\n"
        "[model-alias default/small]\nmodel=org/model\n"
        "[model-limit default/org/*]\ncontext_window_tokens=64000\n"
        "[model-limit default/only-image]\nimage_tokens=1025\n"
        "[tool]\nsecret=${ONE}\nsecret=./file key\nsecret=\"${literal}\"\n";
    static const char *const invalid[] = {"[provider]\n", "[provider:first]\n",
        "[provider p]\napi_key_env=OLD\n", "[provider p]\nauth=env\n", "[tool]\nsecret_env=OLD\n",
        "[provider p]\n[model-limit p]\n", "[model-limit missing]\nmax_input_tokens=1\n",
        "[provider p]\n[model-limit p]\nmax_input_tokens=1\n[model-limit p]\nmax_output_tokens=2\n",
        "[provider p]\n[model-limit p/*]\nmax_input_tokens=1\nmax_input_tokens=2\n",
        "[provider p]\n[model-alias p/a]\n", "[provider p]\n[model-alias p/a]\nmodel=m\nmodel=n\n",
        "[provider p]\n[model-alias p/a]\nmodel=m\n[model-alias p/a]\nmodel=n\n",
        "[provider p]\n[model-alias p/a/b]\nmodel=m\n",
        "[provider p]\n[model-limit p]\nimage_tokens=0\n",
        "[provider p]\n[model-limit p]\nimage_tokens=4000000001\n",
        "[provider p]\n[model-limit p]\nimage_tokens=1\nimage_tokens=2\n"};
    struct snag_config config;
    struct snag_model_limit_config limits;
    const struct snag_model_limit_config *sources[3];

    write_bytes(path, text, sizeof(text) - 1u);
    assert(chmod(path, 0600) == 0);
    load_config(&config, path, NULL);
    assert(strcmp(snag_config_provider(&config, NULL)->name, "codex-lb") == 0);
    assert(config.providers[0].model_count == 2u && config.providers[1].model_count == 1u);
    assert(strcmp(snag_config_model_upstream(&config.providers[0], "small"), "gpt-6-astra") == 0);
    assert(snag_config_resolve_limits(&config, "codex-lb", "gpt-6-astra", &limits, sources));
    assert(limits.context_window_tokens == 500000u);
    assert(limits.max_input_tokens == 460000u && limits.max_output_tokens == 16000u);
    assert(limits.image_tokens == 800u);
    assert(strcmp(sources[2]->model, "gpt-6-astra") == 0);
    assert(snag_config_resolve_limits(&config, "codex-lb", "small", &limits, sources));
    assert(limits.context_window_tokens == 128000u && !limits.max_input_tokens);
    assert(limits.max_output_tokens == 8000u && strcmp(sources[0]->model, "small") == 0);
    assert(limits.image_tokens == 900u);
    assert(snag_config_resolve_limits(&config, "codex-lb", "large", &limits, sources));
    assert(limits.context_window_tokens == 500000u && !limits.max_output_tokens);
    /* Limits match the provider-local name: the alias "large" sees the
     * provider-wide rule, not the gpt-* patterns of its upstream model. */
    assert(limits.image_tokens == 700u);
    assert(!snag_config_resolve_limits(&config, "default", "small", &limits, sources));
    assert(!limits.image_tokens);
    assert(snag_config_resolve_limits(&config, "default", "org/model", &limits, sources));
    assert(limits.context_window_tokens == 64000u && !limits.max_input_tokens);
    assert(!snag_config_resolve_limits(&config, "default", "only-image", &limits, sources));
    assert(limits.image_tokens == 1025u);
    assert(!snag_config_resolve_limits(&config, "default", "xorg/model", &limits, sources));
    assert(config.secret_count == 3u && config.secrets[2].kind == SNAG_SECRET_LITERAL);
    assert(strcmp(config.secrets[2].value, "${literal}") == 0);
    snag_config_free(&config);
    assert(chmod(path, 0644) == 0);
    expect_invalid(path);
    assert(chmod(path, 0600) == 0);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        write_bytes(path, invalid[i], strlen(invalid[i]));
        expect_invalid(path);
    }
    {
        const char literal_targets[] =
            "[provider p]\n[model-alias p/a]\nmodel=b\n"
            "[model-alias p/b]\nmodel=c\n[model-alias p/self]\nmodel=self\n";
        write_bytes(path, literal_targets, sizeof(literal_targets) - 1u);
        load_config(&config, path, NULL);
        assert(strcmp(snag_config_model_upstream(&config.providers[0], "a"), "b") == 0);
        assert(strcmp(snag_config_model_upstream(&config.providers[0], "b"), "c") == 0);
        assert(strcmp(snag_config_model_upstream(&config.providers[0], "self"), "self") == 0);
        snag_config_free(&config);
    }
}

static void
test_prompt_numbers(const char *path)
{
    const char *values[SNAG_PROMPT_FIELD_COUNT] = {
        "p", "m", "e", "op", "host", "0", "chat", "0", "agent", "session", "3", "7", "9"};
    static const char *const contexts[] = {"0", "9", "10", "99", "100", "?"};
    static const char *const padded[] = {"  0% ", "  9% ", " 10% ", " 99% ", "100% ", "  ?% "};
    static const char *const invalid[] = {"time", "context:", "context:0", "context:04", "hour:0",
        "hour:00", "hour:002", "hour:-2", "hour:+2", "minute: 2", "second:2 ", "hour:2:2",
        "context:511", "hour:0511", "context:99999999999999999999", "model:2", "provider:2",
        "prefill", "prefill_rate", "prefill_speed", "mode:2", "goal_spinner:1",
        "activity_spinner:1", "provider_spinner", "tool_spinner",
        "host:2", "operator:2", "effort:2", "queue:02", "model_nick:2", "session_name:2"};
    char label[SNAG_TERM_LABEL_BYTES], template[256];

    const char identities[] = "{operator}|{model_nick}|{session_name}|{model}"
                              "{chat:C}{rollout-idle:I}{rollout-active:A}";
    expect_ui(path, "prompt", identities, true);
    prompt_heap_buffers = 0u;
    prompt_buffer_probe = true;
    assert(snag_config_prompt_expand(identities, 1u, values, 0xfdu, label, sizeof(label)) == 0);
    prompt_buffer_probe = false;
    assert(prompt_heap_buffers == 0u);
    assert(!strcmp(label, "op|agent|session|mI "));
    unsigned char bounded[5] = {0x55u, 0x55u, 0x55u, 0x55u, 0xa5u};
    const char short_prompt[] = "{chat:x}{rollout-idle:xy}{rollout-active:xyz}";
    assert(snag_config_prompt_expand(short_prompt, 1u, values, 0xfdu,
               (char *)bounded, 4u) == 0);
    assert(!strcmp((char *)bounded, "xy ") && bounded[4] == 0xa5u);
    assert(snag_config_prompt_expand(short_prompt, 2u, values, 0xfdu,
               (char *)bounded, 4u) < 0);
    assert(errno == EOVERFLOW && bounded[4] == 0xa5u);
    values[SNAG_PROMPT_SESSION_NAME] = "build {literal} α";
    for (unsigned int mode = 0u; mode < 3u; ++mode) {
        assert(
            snag_config_prompt_expand(identities, mode, values, 0xfdu, label, sizeof(label)) == 0);
        assert(strncmp(label, "op|agent|build {literal} α|m", strlen(label) - 2u) == 0);
    }
    values[SNAG_PROMPT_SESSION_NAME] = "";
    assert(snag_config_prompt_expand(identities, 1u, values, 0xfdu, label, sizeof(label)) == 0);
    assert(strcmp(label, "op|agent||mI ") == 0);

    for (size_t i = 0u; i < sizeof(contexts) / sizeof(contexts[0]); ++i) {
        values[SNAG_PROMPT_CONTEXT] = contexts[i];
        assert(snag_config_prompt_expand("{chat:{context:3}%}{rollout-idle:x}{rollout-active:y}",
                   0u, values, 0xfdu, label, sizeof(label)) == 0);
        assert(strcmp(label, padded[i]) == 0);
    }
    assert(
        snag_config_prompt_expand("{chat:{hour}:{minute}:{second}/{hour:2}:{minute:02}:{second:02}}"
                                  "{rollout-idle:x}{rollout-active:y}",
            0u, values, 0xfdu, label, sizeof(label)) == 0);
    assert(strcmp(label, "3:7:9/ 3:07:09 ") == 0);
    for (unsigned int i = 0u; i <= 60u; ++i) {
        char number[4], expected[16];

        assert(snprintf(number, sizeof(number), "%u", i) > 0);
        values[SNAG_PROMPT_SECOND] = number;
        assert(snprintf(expected, sizeof(expected), "%u/%2u/%02u ", i, i, i) > 0);
        assert(snag_config_prompt_expand("{chat:{second}/{second:2}/{second:02}}{rollout-idle:x}"
                                         "{rollout-active:y}",
                   0u, values, 0xfdu, label, sizeof(label)) == 0);
        assert(strcmp(label, expected) == 0);
    }
    values[SNAG_PROMPT_CONTEXT] = "100";
    values[SNAG_PROMPT_HOUR] = "23";
    values[SNAG_PROMPT_MINUTE] = "59";
    values[SNAG_PROMPT_SECOND] = "60";
    assert(snag_config_prompt_expand("{chat:{context:2}%/{hour:1}:{minute:1}:{second:01}}"
                                     "{rollout-idle:x}{rollout-active:y}",
               0u, values, 0xfdu, label, sizeof(label)) == 0);
    assert(strcmp(label, "100%/23:59:60 ") == 0);
    values[SNAG_PROMPT_HOUR] = values[SNAG_PROMPT_MINUTE] = values[SNAG_PROMPT_SECOND] = "--";
    assert(snag_config_prompt_expand("{chat:{hour:02}:{minute:03}:{second:3}}{rollout-idle:x}"
                                     "{rollout-active:y}",
               0u, values, 0xfdu, label, sizeof(label)) == 0);
    assert(strcmp(label, "--: --: -- ") == 0);
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(snprintf(template, sizeof(template), "{chat:x}{rollout-idle:y}{rollout-active:{%s}}",
                   invalid[i]) > 0);
        expect_ui(path, "prompt", template, false);
        /* Even an inactive mode must reject malformed numeric formats. */
        assert(snag_config_prompt_expand(template, 0u, values, 0xfdu, label, sizeof(label)) < 0);
    }
    expect_ui(
        path, "prompt", "{chat:{hour:0510}}{rollout-idle:{context:510}}{rollout-active:y}", true);
    assert(snag_config_prompt_expand("{chat:{context:510}}{rollout-idle:x}{rollout-active:y}", 0u,
               values, 0xfdu, label, sizeof(label)) == 0);
    assert(strlen(label) == sizeof(label) - 1u);
    assert(strcmp(label + 507u, "100 ") == 0);
    assert(snag_config_prompt_expand("{chat:{context:510}x}{rollout-idle:x}{rollout-active:y}", 0u,
               values, 0xfdu, label, sizeof(label)) < 0);
    assert(snag_config_prompt_expand("{chat:\\{{hour:02}\\}\\\\}{rollout-idle:x}{rollout-active:y}",
               0u, values, 0xfdu, label, sizeof(label)) == 0);
    assert(strcmp(label, "{--}\\ ") == 0);
    for (unsigned int queued = 0u; queued < 2u; ++queued) {
        values[SNAG_PROMPT_QUEUE] = queued ? "12" : "0";
        for (unsigned int mode = 0u; mode < 3u; ++mode) {
            assert(snag_config_prompt_expand(
                       "{queued:[{queue:3}] }{chat:{queue}}{rollout-idle:{queue}}"
                       "{rollout-active:{queue}}{queued:!}",
                       mode, values, 0xfdu, label, sizeof(label)) == 0);
            assert(strcmp(label, queued ? "[ 12] 12! " : "0 ") == 0);
        }
    }
    for (unsigned int mode = 0u; mode < 3u; ++mode) {
        assert(snag_config_prompt_expand("{activity_spinner}{chat:C}{hour:02}{rollout-idle:I}"
                                         "{rollout-active:A}{goal_spinner}",
                   mode, values, 0xfdu, label, sizeof(label)) == 0);
        assert(strcmp(label, mode == 0u   ? "\xfe"
                                            "C--\xfd "
                             : mode == 1u ? "\xfe--I\xfd "
                                          : "\xfe--A\xfd ") == 0);
    }
}

static void
test_openrouter_provider(void)
{
    static const struct {
        const char *url;
        bool openrouter;
    } cases[] = {{"https://openrouter.ai/api/v1", true}, {"https://openrouter.ai/api/v1/", true},
        {"https://openrouter.ai", true}, {"http://OPENROUTER.AI:80/api/v1", true},
        {"https://OpenRouter.Ai.:443/api/v1", true}, {"https://openrouter.ai.", true},
        {"https://openrouter.ai:65535/api/v1", true}, {"https://api.openai.com", false},
        {"http://127.0.0.1:2455/backend-api/codex", false},
        {"https://example.test/openrouter.ai/api/v1", false},
        {"https://openrouter.ai.example.test/api/v1", false},
        {"https://notopenrouter.ai/api/v1", false}, {"https://api.openrouter.ai/api/v1", false},
        {"https://openrouter.ai@elsewhere.test/api/v1", false},
        {"https://user@openrouter.ai/api/v1", false},
        {"https://openrouter.ai:443@elsewhere.test/api/v1", false},
        {"https://openrouter.ai:0/api/v1", false}, {"https://openrouter.ai:65536/api/v1", false},
        {"https://openrouter.ai:999999999999/api/v1", false},
        {"https://openrouter.ai:/api/v1", false}, {"https://openrouter.ai:abc/api/v1", false},
        {"https://openrouter.ai..", false}, {"https://openrouter.ai?host=example.test", false},
        {"ftp://openrouter.ai/api/v1", false}, {"", false}};
    struct snag_provider_config provider = {0};

    assert(!snag_config_provider_is_openrouter(NULL));
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        (void)snprintf(provider.base_url, sizeof(provider.base_url), "%s", cases[i].url);
        (void)snprintf(provider.name, sizeof(provider.name), "%s",
            cases[i].openrouter ? "arbitrary" : "openrouter");
        assert(snag_config_provider_is_openrouter(&provider) == cases[i].openrouter);
    }
}

static void
test_io_rules(const char *path)
{
    struct snag_config config;
    static const char valid[] = "[provider openai]\n"
                                "api_key = ${OPENAI_API_KEY}\n"
                                "[rule deny-exec]\n"
                                "match = {\"/kind\":\"^tool_call$\",\"/tool\":\"^exec_command$\"}\n"
                                "action = deny\n"
                                "message = \"Commands are disabled in this workspace.\"\n";
    static const char invalid[] = "[provider openai]\n"
                                  "api_key = ${OPENAI_API_KEY}\n"
                                  "[rule old-chain]\n"
                                  "chain = out\n"
                                  "action = deny\n"
                                  "message = \"removed\"\n";

    write_bytes(path, valid, sizeof(valid) - 1u);
    load_config(&config, path, NULL);
    assert(config.rules && !snag_rules_empty(config.rules));
    snag_config_free(&config);

    write_bytes(path, invalid, sizeof(invalid) - 1u);
    expect_invalid(path);
}

static void
test_many_model_aliases(const char *path)
{
    struct snag_config config;
    char text[16384];
    size_t used = 0u;

    used += (size_t)snprintf(text + used, sizeof(text) - used, "[provider p]\n");
    for (unsigned int i = 0u; i < 140u; ++i)
        used += (size_t)snprintf(
            text + used, sizeof(text) - used, "[model-alias p/m%u]\nmodel=upstream-%u\n", i, i);
    write_bytes(path, text, used);
    load_config(&config, path, NULL);
    assert(config.provider_count == 1u);
    assert(config.providers[0].model_count == 140u);
    snag_config_free(&config);
}

static void
test_spinner_frames(const char *path)
{
    char value[128];
    size_t used;

    /* The frame count follows the value's byte bound; the former 16-frame
     * ceiling is gone, so a longer sequence must load. */
    used = (size_t)snprintf(value, sizeof(value), "\"\\0");
    for (unsigned int i = 0u; i < 40u; ++i)
        used += (size_t)snprintf(value + used, sizeof(value) - used, "%c", (char)('a' + i % 26u));
    used += (size_t)snprintf(value + used, sizeof(value) - used, "\"");
    assert(used < sizeof(value));
    expect_ui(path, "prompt_spinner_goal", value, true);

    /* The per-entry string bound still rejects an over-long sequence. */
    used = (size_t)snprintf(value, sizeof(value), "\"\\0");
    for (unsigned int i = 0u; i < 67u; ++i)
        used += (size_t)snprintf(value + used, sizeof(value) - used, "%c", (char)('a' + i % 26u));
    used += (size_t)snprintf(value + used, sizeof(value) - used, "\"");
    assert(used < sizeof(value));
    expect_ui(path, "prompt_spinner_goal", value, false);
}

static void
test_many_providers_and_limits(const char *path)
{
    struct snag_config config;
    struct snag_model_limit_config resolved;
    char text[16384];
    size_t used = 0u;

    for (unsigned int i = 0u; i < 20u; ++i)
        used += (size_t)snprintf(text + used, sizeof(text) - used, "[provider p%u]\n", i);
    for (unsigned int i = 0u; i < 140u; ++i)
        used += (size_t)snprintf(text + used, sizeof(text) - used,
            "[model-limit p0/m%u]\ncontext_window_tokens = %u\n", i, 1000u + i);
    assert(used < sizeof(text));
    write_bytes(path, text, used);
    load_config(&config, path, NULL);
    assert(config.provider_count == 20u);
    assert(config.model_limit_count == 140u);
    assert(snag_config_provider(&config, "p19") != NULL);
    assert(snag_config_resolve_limits(&config, "p0", "m139", &resolved, NULL));
    assert(resolved.context_window_tokens == 1139u);
    snag_config_free(&config);
}

static void
test_many_config_secrets(const char *path)
{
    struct snag_config config;
    char text[4096];
    size_t used = 0u;

    used += (size_t)snprintf(text + used, sizeof(text) - used,
        "[provider openai]\napi_key = ${OPENAI_API_KEY}\n[tool]\n");
    for (unsigned int i = 0u; i < 70u; ++i)
        used += (size_t)snprintf(text + used, sizeof(text) - used, "secret = \"many-%u\"\n", i);
    write_bytes(path, text, used);
    load_config(&config, path, NULL);
    assert(config.secret_count == 70u);
    assert(config.secrets[69].kind == SNAG_SECRET_LITERAL);
    snag_config_free(&config);
}

static void
test_context_configuration_save(const char *path)
{
    const char *cases[] = {"[provider first]\n[agent]\nmodel=chosen\n# keep this comment\n",
        "[provider first]\n[model-limit first/chosen]\nmax_output_tokens=100\n[ui]\n",
        ("[provider first]\r\n[model-limit  first/chosen]\r\n"
         "context_window_tokens=1000\r\n# retain this rule\r\nmax_output_tokens=100\r\n")};
    char error[256] = {0};
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct snag_config config;
        struct snag_config loaded;
        write_bytes(path, cases[i], strlen(cases[i]));
        load_config(&config, path, NULL);
        for (uint64_t tokens = 500000u; tokens <= 600000u; tokens += 100000u) {
            assert(snag_config_save_context(
                       &config, path, false, "first", "chosen", tokens, error, sizeof(error)) == 0);
            load_config(&loaded, path, NULL);
            assert(loaded.model_limit_count == 1u && config.model_limit_count == 1u);
            assert(loaded.model_limits[0].context_window_tokens == tokens);
            assert(config.model_limits[0].context_window_tokens == tokens);
            assert(loaded.model_limits[0].max_output_tokens == (i ? 100u : 0u));
            snag_config_free(&loaded);
        }
        struct stat before;
        struct stat after;
        assert(stat(path, &before) == 0);
        assert(snag_config_save_context(
                   &config, path, false, "first", "chosen", 0u, error, sizeof(error)) < 0);
        assert(snag_config_save_context(&config, path, false, "first", "chosen",
                   UINT64_C(4000000001), error, sizeof(error)) < 0);
        assert(snag_config_save_context(
                   &config, path, false, "missing", "chosen", 500000u, error, sizeof(error)) < 0);
        if (i) {
            assert(snag_config_save_context(
                       &config, path, false, "first", "chosen", 50u, error, sizeof(error)) < 0);
        }
        assert(stat(path, &after) == 0 && before.st_ino == after.st_ino);
        assert(config.model_limits[0].context_window_tokens == 600000u);
        snag_config_free(&config);
    }
    assert(unlink(path) == 0);
    struct snag_config config;
    snag_config_init(&config);
    assert(snag_config_save_context(
               &config, path, false, "openai", "chosen", 500000u, error, sizeof(error)) < 0);
    assert(access(path, F_OK) < 0);
    assert(snag_config_save_context(
               &config, path, true, "openai", "chosen", 500000u, error, sizeof(error)) == 0);
    snag_config_free(&config);
    load_config(&config, path, NULL);
    assert(config.model_limits[0].context_window_tokens == 500000u);
    snag_config_free(&config);
}

static void
test_resident_voice_configuration(const char *path)
{
    const char valid[] = "[provider voice]\n[audio]\nprovider=voice\n"
        "conversation_model=voice-conversation\nvoice_assets=/opt/voice-models\nvoice=cove\n";
    write_bytes(path, valid, sizeof(valid) - 1u);
    struct snag_config config;
    load_config(&config, path, NULL);
    assert(!strcmp(config.audio.conversation_model, "voice-conversation"));
    assert(!strcmp(config.audio.voice_assets, "/opt/voice-models"));
    assert(!config.audio.provider_transcription);
    assert(!strcmp(config.audio.voice, "cove"));
    assert(!config.audio.realtime_model[0]);
    snag_config_free(&config);
    char enabled[1024];
    int size = snprintf(enabled, sizeof(enabled), "%sprovider_transcription=true\n", valid);
    assert(size > 0 && (size_t)size < sizeof(enabled));
    write_bytes(path, enabled, (size_t)size);
    load_config(&config, path, NULL);
    assert(config.audio.provider_transcription);
    assert(!config.audio.transcription_provider[0]);
    snag_config_free(&config);
    size = snprintf(enabled, sizeof(enabled),
        "%sprovider_transcription=true\ntranscription_provider=recognizer\n"
        "[provider recognizer]\nbase_url=https://audio.example/v1\napi_key=fixture-key\n", valid);
    assert(size > 0 && (size_t)size < sizeof(enabled));
    write_bytes(path, enabled, (size_t)size);
    load_config(&config, path, NULL);
    assert(!strcmp(config.audio.transcription_provider, "recognizer"));
    snag_config_free(&config);
    const char *invalid[] = {
        "conversation_model=voice-conversation\n",
        "provider_transcription=true\n",
        ("conversation_model=voice-conversation\nvoice_assets=/opt/voice-models\n"
         "provider_transcription=true\ntranscription_provider=missing\n"),
        ("conversation_model=voice-conversation\nvoice_assets=/opt/voice-models\n"
         "transcription_provider=openai\n"),
        ("conversation_model=voice-conversation\nvoice_assets=/opt/voice-models\n"
         "provider_transcription=maybe\n"),
        "voice_assets=/opt/voice-models\n",
        "conversation_model=voice-conversation\nvoice_assets=relative\n",
        ("conversation_model=voice-conversation\nvoice_assets=/opt/voice-models\n"
         "realtime_model=native-voice\n"),
    };
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char text[1024];
        int length = snprintf(text, sizeof(text), "[audio]\n%s", invalid[i]);
        assert(length > 0 && (size_t)length < sizeof(text));
        write_bytes(path, text, (size_t)length);
        expect_invalid(path);
    }
}

int
main(void)
{
    static const char valid[] =
        "[agent]\n"
        "provider = backup\n"
        "model = gpt-5.5\n"
        "reasoning_effort = future-effort\n"
        "max_goal_prompt_bytes = 123456\n"
        "read_agents_md = false\n"
        "allow_model_change = true\n"
        "\n[audio]\nprovider=backup\nlisten_model=listen-fixture\ntranscribe_model=transcribe-"
        "fixture\n"
        "speech_model=speech-fixture\nrealtime_model=realtime-fixture\nvoice=alloy\ncapture_device="
        "USB microphone\nplayback_device=USB speaker\n"
        "\n[provider default]\n"
        "connect_timeout_ms = 1000\n"
        "idle_timeout_ms = 2000\n"
        "request_timeout_ms = 3000\n"
        "auto_compact_input_tokens = 12345\n"
        "base_url = http://127.0.0.1:2455/backend-api/codex/\n"
        "api_key = ${CODEX_LB_API_KEY}\n"
        "openrouter_referer = https://github.com/snajpa/snajpagent\n"
        "openrouter_title = snajpagent\n"
        "exact_token_count = false\n"
        "native_compaction = 0\n"
        "\n[provider backup]\n"
        "base_url = https://backup.example.test/v1\n"
        "api_key = ${BACKUP_API_KEY}\n"
        "exact_token_count = true\n"
        "\n[model-limit default/gpt-5.5]\n"
        "context_window_tokens = 1050000\n"
        "max_input_tokens = 922000\n"
        "max_output_tokens = 128000\n"
        "\n[model-limit backup/org/model/with/slashes]\n"
        "max_input_tokens = 4000000000\n"
        "\n[ui]\n"
        "color = never\n"
        "markdown = false\n"
        "resume_history_turns = 0\n"
        "typing_pause_ms = 750\n"
        "prompt = pre{chat:{operator}{goal_spinner}:}{rollout-idle:{provider}/{model}/{effort} "
        "{context}{activity_spinner}›}{rollout-active:{mode}{activity_spinner}»}\n"
        "prompt_spinner_goal = \"\\0◆\"\n"
        "prompt_spinner_provider = \" \\|/-\"\n"
        "prompt_spinner_tool = \" \"\n"
        "prompt_spinner_per_second = 60\n"
        "\n[metrics]\n"
        "refresh_seconds = 9\n"
        "\n[irc]\n"
        "listen = 127.0.0.1:7667\n"
        "client = irc-a.example\n"
        "client = [2001:db8::20]:7667\n"
        "model_nick = builder\n"
        "operator_nick = alice\n"
        "room_name = build-host\n"
        "history_lines = 321\n"
        "\n[tool]\n"
        "default_yield_ms = 0\n"
        "default_timeout_ms = 4000\n"
        "max_timeout_ms = 5000\n"
        "max_output_tokens = 7654\n"
        "max_output_bytes = 123456\n"
        "secret = ${TOKEN_ONE}\nsecret = ${TOKEN_TWO}\n";
    const char *tmp = getenv("TMPDIR");
    char *temp = snag_path_join(tmp ? tmp : "/tmp", "snajpagent-config-XXXXXX");
    char dotdir[4096];
    char path[4096];
    char link_path[4096];
    char error[256];
    struct snag_config config;
    char *shell;

    assert(setlocale(LC_CTYPE, "") != NULL);
    assert(temp && mkdtemp(temp));
    assert(snprintf(dotdir, sizeof(dotdir), "%s/dotdir", temp) > 0);
    assert(mkdir(dotdir, 0700) == 0);

    load_config(&config, NULL, dotdir);
    assert(strcmp(config.model, "default") == 0);
    assert(config.provider[0] == '\0');
    assert(strcmp(config.reasoning_effort, "default") == 0);
    assert(config.max_goal_prompt_bytes == 4096u);
    assert(config.max_turn_retries == 5u);
    assert(config.retry_auto);
    assert(config.read_agents_md);
    assert(!config.allow_model_change);
#ifdef SNAJPAGENT_UPDATE_URL
    assert(config.auto_update == (strchr(SNAJPAGENT_VERSION, '-') == NULL));
    assert(strcmp(config.update_url, SNAJPAGENT_UPDATE_URL) == 0);
#else
    assert(!config.auto_update && !config.update_url[0]);
#endif
    assert(config.markdown);
    assert(config.metrics_refresh_seconds == SNAG_CONFIG_METRICS_REFRESH_SECONDS);
    assert(config.resume_history_turns == 1u);
    assert(config.typing_pause_ms == 500u);
    assert(strstr(config.prompt,
               "{activity_spinner}{goal_spinner} {hour:02}:{minute:02}:{second:02} ") ==
           config.prompt);
    assert(strstr(config.prompt, "{context:3}%"));
    assert(strstr(config.prompt, "{goal_spinner}") != NULL);
    assert(strcmp(config.prompt_spinner_goal, " ⚑") == 0);
    assert(strcmp(config.prompt_spinner_provider, " ◴◷◶◵") == 0);
    assert(strcmp(config.prompt_spinner_tool, " ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏") == 0);
    assert(config.prompt_spinner_per_second == 8u);
    assert(config.prompt_tool_spinner_off_delay_ms == 500u);
    {
        static const char *const contexts[] = {"0", "9", "10", "99", "100", "?"};
        static const char *const queues[] = {"0", "1", "9", "10", "128"};
        const char *values[SNAG_PROMPT_FIELD_COUNT] = {
            "p", "m", "e", "op", "host", "0", "chat", "0", "agent", "session", "3", "7", "9"};
        char expanded[128], expected[128], badge[32];

        for (size_t q = 0u; q < sizeof(queues) / sizeof(queues[0]); ++q) {
            values[SNAG_PROMPT_QUEUE] = queues[q];
            badge[0] = '\0';
            if (q) assert(snprintf(badge, sizeof(badge), "(%s) ", queues[q]) > 0);
            assert(snag_config_prompt_expand(
                       config.prompt, 0u, values, 0xfdu, expanded, sizeof(expanded)) == 0);
            assert(strcmp(expanded, "\xfe\xfd 03:07:09 op@host : ") == 0);
            for (size_t i = 0u; i < sizeof(contexts) / sizeof(contexts[0]); ++i) {
                values[SNAG_PROMPT_CONTEXT] = contexts[i];
                for (unsigned int mode = 1u; mode <= 2u; ++mode) {
                    assert(snag_config_prompt_expand(config.prompt, mode, values, 0xfdu, expanded,
                               sizeof(expanded)) == 0);
                    assert(snprintf(expected, sizeof(expected), "%s 03:07:09 p/m/e %3s%% %s%s ",
                               "\xfe\xfd", contexts[i], badge, mode == 1u ? "›" : "»") > 0);
                    assert(strcmp(expanded, expected) == 0);
                }
            }
        }
    }
    assert(!config.irc.listen_explicit);
    assert(strcmp(config.irc.listen, "localhost:6667") == 0);
    assert(config.irc.client_count == 0u);
    assert(config.irc.history_lines == 200u);
    assert(config.default_timeout_ms == 0u);
    assert(config.max_timeout_ms == 86400000u);
    assert(config.tool_output_bytes == 6000u);
    assert(config.max_parallel_commands == 4u);
    assert(config.providers[0].parallel_tool_calls);
    assert(config.display_output_bytes == 0u);
    assert(config.provider_count == 1u);
    assert(strcmp(config.providers[0].name, "openai") == 0);
    assert(config.providers[0].auto_compact_input_tokens == SNAG_CONFIG_COMPACT_AUTO);
    assert(config.providers[0].exact_token_count == SNAG_TOKEN_COUNT_AUTO);
    assert(config.providers[0].native_compaction);
    test_openrouter_provider();
    assert(strcmp(config.providers[0].base_url, "https://api.openai.com") == 0);
    assert(strcmp(config.providers[0].api_key.value, "OPENAI_API_KEY") == 0);
    assert(config.providers[0].openrouter_referer[0] == '\0');
    assert(config.providers[0].openrouter_title[0] == '\0');
    assert(config.secret_count == 0u);
    shell = snag_default_shell();
    assert(shell);
    assert(strcmp(config.shell, shell) == 0);
    free(shell);
    snag_config_free(&config);

    /* Resolution validates the target, but must not replace a shell alias. */
    assert(snprintf(link_path, sizeof(link_path), "%s/shell-alias", temp) > 0);
    shell = snag_default_shell();
    assert(shell && symlink(shell, link_path) == 0);
    free(shell);
    assert(snprintf(path, sizeof(path), "%s/shell.ini", temp) > 0);
    char shell_config[8192];
    int shell_len = snprintf(shell_config, sizeof(shell_config), "[tool]\nshell = %s\n", link_path);
    assert(shell_len > 0 && (size_t)shell_len < sizeof(shell_config));
    write_bytes(path, shell_config, (size_t)shell_len);
    load_config(&config, path, dotdir);
    assert(strcmp(config.shell, link_path) == 0);
    snag_config_free(&config);
    assert(unlink(path) == 0 && unlink(link_path) == 0);

    assert(snprintf(path, sizeof(path), "%s/valid.ini", temp) > 0);
    write_bytes(path, valid, sizeof(valid) - 1u);
    snag_config_init(&config);
    config.irc.model_nick_implicit = true;
    config.irc.operator_nick_implicit = true;
    assert(snag_config_load(&config, path, dotdir, error, sizeof(error)) == 0);
    assert(strcmp(config.model, "gpt-5.5") == 0);
    assert(strcmp(config.provider, "backup") == 0);
    assert(config.metrics_refresh_seconds == 9u);
    assert(!strcmp(config.audio.provider, "backup"));
    assert(!strcmp(config.audio.listen_model, "listen-fixture"));
    assert(!strcmp(config.audio.transcribe_model, "transcribe-fixture"));
    assert(!strcmp(config.audio.speech_model, "speech-fixture"));
    assert(!strcmp(config.audio.realtime_model, "realtime-fixture"));
    assert(!strcmp(config.audio.voice, "alloy"));
    assert(!strcmp(config.audio.capture_device, "USB microphone"));
    assert(!strcmp(config.audio.playback_device, "USB speaker"));
    assert(strcmp(config.reasoning_effort, "future-effort") == 0);
    assert(config.max_goal_prompt_bytes == 123456u);
    assert(!config.read_agents_md);
    assert(config.allow_model_change);
    assert(config.provider_count == 2u);
    assert(strcmp(config.providers[0].name, "default") == 0);
    assert(config.providers[0].connect_timeout_ms == 1000u);
    assert(config.providers[0].idle_timeout_ms == 2000u);
    assert(config.providers[0].request_timeout_ms == 3000u);
    assert(config.providers[0].auto_compact_input_tokens == 12345u);
    assert(strcmp(config.providers[0].base_url, "http://127.0.0.1:2455/backend-api/codex") == 0);
    assert(strcmp(config.providers[0].api_key.value, "CODEX_LB_API_KEY") == 0);
    assert(strcmp(config.providers[0].openrouter_referer, "https://github.com/snajpa/snajpagent") ==
           0);
    assert(strcmp(config.providers[0].openrouter_title, "snajpagent") == 0);
    assert(config.providers[0].exact_token_count == SNAG_TOKEN_COUNT_OFF);
    assert(!config.providers[0].native_compaction);
    assert(strcmp(config.providers[1].name, "backup") == 0);
    assert(strcmp(config.providers[1].base_url, "https://backup.example.test/v1") == 0);
    assert(strcmp(config.providers[1].api_key.value, "BACKUP_API_KEY") == 0);
    assert(config.providers[1].exact_token_count == SNAG_TOKEN_COUNT_STRICT);
    assert(config.model_limit_count == 2u);
    {
        struct snag_model_limit_config resolved;
        const struct snag_model_limit_config *limit = &resolved;
        assert(snag_config_resolve_limits(&config, "default", "gpt-5.5", &resolved, NULL));
        assert(limit->context_window_tokens == UINT64_C(1050000));
        assert(limit->max_input_tokens == UINT64_C(922000));
        assert(limit->max_output_tokens == UINT64_C(128000));
    }
    {
        struct snag_model_limit_config resolved;
        const struct snag_model_limit_config *limit = &resolved;
        assert(snag_config_resolve_limits(
            &config, "backup", "org/model/with/slashes", &resolved, NULL));
        assert(!limit->context_window_tokens);
        assert(limit->max_input_tokens == SNAG_CONFIG_TOKEN_LIMIT_MAX);
        assert(!limit->max_output_tokens);
    }
    {
        struct snag_model_limit_config resolved;
        assert(!snag_config_resolve_limits(&config, "default", "missing", &resolved, NULL));
    }
    assert(snag_config_provider(&config, NULL) == &config.providers[0]);
    assert(snag_config_provider(&config, "backup") == &config.providers[1]);
    assert(snag_config_provider(&config, "missing") == NULL);
    assert(config.color == SNAG_COLOR_NEVER);
    assert(!config.markdown);
    assert(config.resume_history_turns == 0u);
    assert(config.typing_pause_ms == 750u);
    assert(strncmp(config.prompt, "pre{chat:", 9u) == 0);
    assert(strcmp(config.prompt_spinner_goal, "\\0◆") == 0);
    assert(strcmp(config.prompt_spinner_provider, " \\|/-") == 0);
    assert(strcmp(config.prompt_spinner_tool, " ") == 0);
    assert(config.prompt_spinner_per_second == 60u);
    assert(config.irc.listen_explicit);
    assert(strcmp(config.irc.listen, "127.0.0.1:7667") == 0);
    assert(config.irc.client_count == 2u);
    assert(strcmp(config.irc.clients[0], "irc-a.example") == 0);
    assert(strcmp(config.irc.clients[1], "[2001:db8::20]:7667") == 0);
    assert(strcmp(config.irc.model_nick, "builder") == 0);
    assert(strcmp(config.irc.operator_nick, "alice") == 0);
    assert(!config.irc.model_nick_implicit);
    assert(!config.irc.operator_nick_implicit);
    assert(strcmp(config.irc.room_name, "build-host") == 0);
    assert(config.irc.history_lines == 321u);
    assert(config.default_yield_ms == 0u);
    assert(config.default_timeout_ms == 4000u);
    assert(config.max_timeout_ms == 5000u);
    assert(config.tool_output_bytes == 30616u);
    assert(config.display_output_bytes == 123456u);
    assert(config.secret_count == 2u);
    assert(strcmp(config.secrets[0].value, "TOKEN_ONE") == 0);
    assert(strcmp(config.secrets[1].value, "TOKEN_TWO") == 0);
    snag_config_free(&config);

    assert(snprintf(path, sizeof(path), "%s/config.ini", dotdir) > 0);
    write_bytes(path, valid, sizeof(valid) - 1u);
    load_config(&config, NULL, dotdir);
    assert(config.provider_count == 2u);
    assert(strcmp(config.providers[0].name, "default") == 0);
    assert(strcmp(config.providers[1].name, "backup") == 0);
    snag_config_free(&config);

    assert(snprintf(path, sizeof(path), "%s/valid.ini", temp) > 0);

    static const struct {
        const char *key, *value;
        bool valid;
    } ui_cases[] = {
        {"prompt_spinner_goal", "\"\\0\"", true},
        {"prompt_spinner_goal", "\" \"", true},
        {"prompt_spinner_goal", "\"\\0◆\"", true},
        {"prompt_spinner_goal", "\"\\0abcdefghijklmnop\"", true},
        {"prompt_spinner_goal", "\"\\0abcdefghijklmnopq\"", true},
        {"prompt_spinner_goal", "\"\"", false},
        {"prompt_spinner_goal", "unquoted", false},
        {"prompt_spinner_goal", "\" aab\"", false},
        {"prompt_spinner_goal",
            "\"\\0"
            "\xcc\x81"
            "\"",
            false},
        {"prompt_spinner_goal",
            "\"\\0"
            "\xe2\x80\x8b"
            "\"",
            false},
        {"prompt_spinner_goal",
            "\"\\0"
            "\xe2\x80\xae"
            "\"",
            false},
        {"prompt_spinner_goal",
            "\"\\0"
            "\xe7\x95\x8c"
            "\"",
            false},
        {"prompt_spinner_interrupt", "\" x\"", false},
        {"prompt_spinner_per_second", "0", false},
        {"prompt_spinner_per_second", "61", false},
        {"prompt_tool_spinner_off_delay_ms", "0", true},
        {"prompt_tool_spinner_off_delay_ms", "60000", true},
        {"prompt_tool_spinner_off_delay_ms", "60001", false},
        {"prompt_tool_spinner_off_delay_ms", "-1", false},
        {"prompt", "{chat:x}{rollout-idle:y}{rollout-active:z}", true},
        {"prompt", "{chat:x}{chat:y}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{chat:x}{rollout-idle:y}", false},
        {"prompt",
            "{hour:02}{activity_spinner}{chat:x}{rollout-idle:y}"
            "{rollout-active:z}{goal_spinner}",
            true},
        {"prompt",
            "{activity_spinner}{chat:x}{rollout-idle:y}"
            "{rollout-active:z}{activity_spinner}",
            false},
        {"prompt", "{goal_spinner}{chat:x}{rollout-idle:{goal_spinner}}{rollout-active:z}", false},
        {"prompt", "{chat:{goal_spinner}}{rollout-idle:y}{rollout-active:z}{goal_spinner}", false},
        {"prompt", "{unknown}{chat:x}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{hour:0}{chat:x}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{queued:{unknown}}{chat:x}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{queued:}{chat:x}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{queued:x{chat:y}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt",
            "{queued:{goal_spinner}}{chat:{goal_spinner}}"
            "{rollout-idle:y}{rollout-active:z}",
            false},
        {"prompt", "{chat:{rollout-idle:x}}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt", "{chat:{unknown}}{rollout-idle:y}{rollout-active:z}", false},
        {"prompt",
            "{chat:{goal_spinner}{goal_spinner}}{rollout-idle:y}"
            "{rollout-active:z}",
            false},
        {"prompt",
            "{chat:{activity_spinner}{activity_spinner}}{rollout-idle:y}"
            "{rollout-active:z}",
            false},
        {"prompt", "{chat:}{rollout-idle:y}{rollout-active:z}", false},
        {"pager", "on", true},
        {"pager", "off", true},
        {"pager", "less -R %s", true},
        {"pager", "", false},
    };
    for (size_t i = 0u; i < sizeof(ui_cases) / sizeof(ui_cases[0]); ++i)
        expect_ui(path, ui_cases[i].key, ui_cases[i].value, ui_cases[i].valid);
    {
        struct snag_config defaults;
        snag_config_init(&defaults);
        assert(strcmp(defaults.pager, "on") == 0);
        snag_config_free(&defaults);
    }
    {
        const char *values[SNAG_PROMPT_FIELD_COUNT] = {"prov", "model", "high", "", "host", "0",
            "rollout-idle", "0", "agent", "", "12", "34", "56"};
        const char template[] = "pre{chat:{hour:02}:{minute:02}:{second:02} {operator}:}"
                                "{rollout-idle:{provider}/{model}/{effort} "
                                "{context}%{goal_spinner}›}{rollout-active:A}";
        const unsigned char expected[] = {'p', 'r', 'e', 'p', 'r', 'o', 'v', '/', 'm', 'o', 'd',
            'e', 'l', '/', 'h', 'i', 'g', 'h', ' ', '0', '%', 0xfd, 0xe2, 0x80, 0xba, ' ', '\0'};
        char expanded[128];

        assert(snag_config_prompt_expand(template, 1u, values, 0xfdu, expanded, sizeof(expanded)) ==
               0);
        assert(memcmp(expanded, expected, sizeof(expected)) == 0);
        assert(snag_config_prompt_expand(template, 0u, values, 0xfdu, expanded, sizeof(expanded)) ==
               0);
        assert(strcmp(expanded, "pre12:34:56 : ") == 0);
        assert(snag_config_prompt_expand("{chat:{operator}}{rollout-idle:x}{rollout-active:y}", 0u,
                   values, 0xfdu, expanded, sizeof(expanded)) < 0);
    }

    test_model_change_setting(path);
    test_model_steering(path);
    test_configured_efforts(path);
    test_output_units(path);
    test_approximate_output_tokens(path);
    test_model_execution(path);
    test_numeric_settings(path);
    test_io_rules(path);
    test_auth_settings(path);
    expect_ui(path, "prompt", "{chat:{rollout-idle:x}}{rollout-idle:y}{rollout-active:z}", false);
    expect_ui(path, "prompt",
        "{chat:{queued:{goal_spinner}{queued:{goal_spinner}}}}"
        "{rollout-idle:y}{rollout-active:z}",
        false);
    expect_ui(path, "prompt",
        "{chat:{goal_spinner}}{rollout-idle:{goal_spinner}}"
        "{rollout-active:{goal_spinner}}",
        true);
    expect_ui(path, "prompt",
        "{queued:{goal_spinner}}{chat:x}{rollout-idle:y}"
        "{rollout-active:z}{goal_spinner}",
        false);
    test_prompt_numbers(path);
    assert(snprintf(link_path, sizeof(link_path), "%s/link.ini", temp) > 0);
    assert(symlink(path, link_path) == 0);
    expect_invalid(link_path);

    write_bytes(path, "[tool]\nmax_timeout_ms=4294967295\n",
        sizeof("[tool]\nmax_timeout_ms=4294967295\n") - 1u);
    load_config(&config, path, dotdir);
    assert(config.max_timeout_ms == UINT32_MAX);
    snag_config_free(&config);
    write_bytes(path, "[tool]\nmax_output_bytes=4294967295\n",
        sizeof("[tool]\nmax_output_bytes=4294967295\n") - 1u);
    load_config(&config, path, dotdir);
    assert(config.display_output_bytes == UINT32_MAX);
    snag_config_free(&config);
    {
        static const unsigned char bad_header[] = {'[', 'p', 'r', 'o', 'v', 'i', 'd', 'e', 'r', ']',
            '\n', 'o', 'p', 'e', 'n', 'r', 'o', 'u', 't', 'e', 'r', '_', 't', 'i', 't', 'l', 'e',
            '=', 0x7f, '\n'};
        write_bytes(path, bad_header, sizeof(bad_header));
        expect_invalid(path);
    }
    {
        static const unsigned char with_nul[] = {'[', 'u', 'i', ']', '\n', 'v', 'e', 'r', 'b', 'o',
            's', 'i', 't', 'y', '=', '1', '\0', '\n'};
        write_bytes(path, with_nul, sizeof(with_nul));
        snag_config_init(&config);
        assert(snag_config_load(&config, path, NULL, error, sizeof(error)) < 0);
        assert(errno == EILSEQ && strstr(error, "valid UTF-8"));
        snag_config_free(&config);
    }
    {
        char *large = malloc(SNAG_CONFIG_FILE_MAX + 1u);
        assert(large);
        memset(large, '#', SNAG_CONFIG_FILE_MAX + 1u);
        write_bytes(path, large, SNAG_CONFIG_FILE_MAX + 1u);
        free(large);
        expect_invalid(path);
    }
    snag_config_init(&config);
    assert(snag_config_load(&config, "relative.ini", dotdir, error, sizeof(error)) < 0);
    snag_config_free(&config);

    {
        static const char preserved[] = "# keep this comment\n"
                                        "[agent]\n"
                                        "model = old\r\n"
                                        "max_goal_prompt_bytes = 123456\n"
                                        "max_turn_retries = 7\n"
                                        "reasoning_effort=low\n"
                                        "\n"
                                        "[provider first]\n"
                                        "base_url = https://first.example.test\n"
                                        "[provider second]\n"
                                        "base_url = https://second.example.test\n";
        static const char expected[] = "# keep this comment\n"
                                       "[agent]\n"
                                       "model = new-model\r\n"
                                       "max_goal_prompt_bytes = 123456\n"
                                       "max_turn_retries = 7\n"
                                       "reasoning_effort = ultra\n"
                                       "\n"
                                       "provider = second\n"
                                       "[provider first]\n"
                                       "base_url = https://first.example.test\n"
                                       "[provider second]\n"
                                       "base_url = https://second.example.test\n";
        char created[4096];
        char bytes[4096];
        struct stat st;
        ssize_t got;
        int fd;

        assert(snprintf(path, sizeof(path), "%s/save.ini", temp) > 0);
        write_bytes(path, preserved, sizeof(preserved) - 1u);
        assert(chmod(path, 0640) == 0);
        assert(snag_config_save_model(
                   path, false, "second", "new-model", "ultra", error, sizeof(error)) == 0);
        assert(stat(path, &st) == 0);
        assert((st.st_mode & 0777u) == 0640u);
        fd = open(path, O_RDONLY);
        assert(fd >= 0);
        got = read(fd, bytes, sizeof(bytes) - 1u);
        assert(got == (ssize_t)(sizeof(expected) - 1u));
        bytes[got] = '\0';
        assert(close(fd) == 0);
        assert(memcmp(bytes, expected, sizeof(expected)) == 0);
        assert(strstr(bytes, "# keep this comment\n") != NULL);
        assert(strstr(bytes, "max_goal_prompt_bytes = 123456\n") != NULL);
        assert(strstr(bytes, "max_turn_retries = 7\n") != NULL);
        assert(strstr(bytes, "base_url = https://first.example.test\n") != NULL);
        assert(strstr(bytes, "provider = second\n") != NULL);
        assert(strstr(bytes, "model = new-model\r\n") != NULL);
        assert(strstr(bytes, "reasoning_effort = ultra\n") != NULL);
        load_config(&config, path, dotdir);
        assert(strcmp(config.provider, "second") == 0);
        assert(strcmp(config.model, "new-model") == 0);
        assert(strcmp(config.reasoning_effort, "ultra") == 0);
        snag_config_free(&config);

        assert(snprintf(created, sizeof(created), "%s/new.ini", dotdir) > 0);
        /* A model-only writer cannot invent the selected provider. */
        mode_t restrictive_mask = umask(0777);
        assert(snag_config_save_model(
                   created, true, "default", "created-model", "medium", error, sizeof(error)) < 0);
        {
            struct snag_provider_config created_provider;
            snag_config_provider_init(&created_provider, "named");
            assert(snag_config_save_provider(created, true, &created_provider, "created-model",
                       "medium", error, sizeof(error)) == 0);
        }
        (void)umask(restrictive_mask);
        assert(stat(created, &st) == 0);
        assert((st.st_mode & 0777u) == 0600u);
        load_config(&config, created, dotdir);
        assert(strcmp(config.provider, "named") == 0);
        assert(strcmp(config.model, "created-model") == 0);
        snag_config_free(&config);

        assert(snprintf(created, sizeof(created), "%s/absent.ini", dotdir) > 0);
        assert(snag_config_save_model(
                   created, false, "default", "nope", "medium", error, sizeof(error)) < 0);
        assert(access(created, F_OK) < 0 && errno == ENOENT);

        fd = open(path, O_RDONLY);
        assert(fd >= 0);
        got = read(fd, bytes, sizeof(bytes));
        assert(got > 0);
        assert(close(fd) == 0);
        assert(snag_config_save_model(
                   path, false, "missing", "nope", "medium", error, sizeof(error)) < 0);
        {
            char after[4096];
            ssize_t after_got;
            fd = open(path, O_RDONLY);
            assert(fd >= 0);
            after_got = read(fd, after, sizeof(after));
            assert(after_got == got);
            assert(memcmp(bytes, after, (size_t)got) == 0);
            assert(close(fd) == 0);
        }
    }

    test_layered_limits_and_secrets(path);
    test_many_config_secrets(path);
    test_many_model_aliases(path);
    test_spinner_frames(path);
    test_top_settings(path);
    test_clipboard_setting(path);
    test_many_providers_and_limits(path);
    test_context_configuration_save(path);
    test_resident_voice_configuration(path);
    assert(unlink(path) == 0);
    free(temp);
    puts("test_config: ok");
    return 0;
}
