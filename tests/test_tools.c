/* SPDX-License-Identifier: GPL-2.0-only */
#include "checked_json.h"
#include "base.h"
#include "config.h"
#include "credential.h"
#include "secret.h"
#include "json.h"
#include "tools.h"
#include "tools_patch.h"
#include "process_host.h"
#include "convert.h"
#include "turn.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <signal.h>
#include <stdatomic.h>
#include <pthread.h>
#include "snag_jansson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static _Atomic uint64_t atomic_sequence;

static void *
advance_atomic_sequence(void *unused)
{
    (void)unused;
    for (unsigned int i = 0; i < 1024u; ++i) atomic_fetch_add(&atomic_sequence, 1u);
    return NULL;
}

static void
test_atomic_sequence(void)
{
    const uint64_t initial = UINT64_C(0x12345678fffffc00);
    pthread_t thread;
    void *result;
    atomic_store(&atomic_sequence, initial);
    assert(pthread_create(&thread, NULL, advance_atomic_sequence, NULL) == 0);
    (void)advance_atomic_sequence(NULL);
    assert(pthread_join(thread, &result) == 0 && result == NULL);
    assert(atomic_load(&atomic_sequence) == initial + 2048u);
    assert(atomic_exchange(&atomic_sequence, 0u) == initial + 2048u);
    assert(atomic_load(&atomic_sequence) == 0u);
}

static void
test_child_wait_ownership(void)
{
    struct snag_child child;
    snag_child_init(&child);
    /* Test wait ownership independently of shell startup and its loader. */
    child.pid = fork();
    assert(child.pid >= 0);
    if (child.pid == 0) _exit(7);
    uint64_t deadline = snag_monotonic_ms() + 1000u;
    int exited;
    while ((exited = snag_child_exited(&child)) == 0 && snag_monotonic_ms() < deadline)
        assert(snag_sleep_ms(1u) == 0);
    assert(exited == 1 && snag_child_exited(&child) == 1 && !child.reaped);
    int status;
    assert(waitpid(child.pid, &status, 0) == child.pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 7);
    assert(snag_child_exited(&child) < 0 && errno == ECHILD && child.reaped);
    snag_child_free(&child);
    child.pid = getpid();
    assert(snag_child_exited(&child) < 0 && errno == ECHILD && child.reaped);
    snag_child_free(&child);
}

static void
test_child_interrupt_mask(const char *self)
{
    sigset_t blocked, saved, current;
    struct sigaction action = {0};
    struct sigaction saved_action;
    char *shell = snag_default_shell();
    char *program = snag_realpath(self);
    assert(shell && program);
    size_t size = strlen(program) + sizeof("SNAG_TEST_HELPER=");
    char *search = malloc(size);
    assert(search && snprintf(search, size, "SNAG_TEST_HELPER=%s", program) > 0);
    char *environment[] = {search, NULL};
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGINT, NULL, &saved_action) == 0);
    assert(sigprocmask(SIG_BLOCK, &blocked, &saved) == 0);
    /* Default and ignored parent dispositions, each with pipes and a PTY. */
    for (unsigned int trial = 0u; trial < 4u; ++trial) {
        struct snag_child child;
        action.sa_handler = trial >= 2u ? SIG_IGN : SIG_DFL;
        assert(sigaction(SIGINT, &action, NULL) == 0);
        snag_child_init(&child);
        assert(snag_child_spawn(&child, shell, "exec \"$SNAG_TEST_HELPER\" --interrupt-child", "/",
                   environment, (trial & 1u) != 0u) == 0);
        struct snag_child_event event = {&child, 0u, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(&event, 1u, SNAG_WAKE_INVALID, 1000) > 0);
        char bytes[32];
        assert(snag_child_read(&child, 0u, bytes, sizeof(bytes)) > 0);
        uint64_t start = snag_monotonic_ms();
        snag_child_signal(&child, SNAG_CHILD_INTERRUPT);
        while (snag_child_exited(&child) == 0 && snag_monotonic_ms() - start < 1000u) {
            assert(snag_sleep_ms(1u) == 0);
        }
        int exited = snag_child_exited(&child);
        if (exited != 1) {
            fprintf(stderr, "child interrupt: ignored=%u pty=%u\n", trial >= 2u, trial & 1u);
            snag_child_free(&child);
        }
        assert(exited == 1 && snag_child_reap(&child) == 0);
        assert(child.signal_number == SIGINT);
        snag_child_free(&child);
        struct sigaction current_action;
        assert(sigaction(SIGINT, NULL, &current_action) == 0);
        assert(current_action.sa_handler == action.sa_handler);
    }
    assert(sigprocmask(SIG_SETMASK, NULL, &current) == 0 && sigismember(&current, SIGINT));
    assert(sigaction(SIGINT, &saved_action, NULL) == 0);
    assert(sigprocmask(SIG_SETMASK, &saved, NULL) == 0);
    free(shell);
    free(program);
    free(search);
}

static void
test_direct_argv(const char *self)
{
    struct snag_child child;
    char *environment[] = {NULL};
    char *program = snag_realpath(self);
    assert(program);
    const char *args[] = {
        program, "--direct-argv-child", "$(touch forbidden)", "with spaces", "", NULL};
    char bytes[256];
    size_t used = 0;
    snag_child_init(&child);
    assert(snag_child_spawn_argv(&child, args, "/", environment) == 0);
    snag_child_close_stream(&child, 2u);
    uint64_t deadline = snag_monotonic_ms() + 3000u;
    bool eof = false;
    while (!eof && snag_monotonic_ms() < deadline) {
        struct snag_child_event event = {&child, 0u, SNAG_CHILD_READ, 0};
        int ready = snag_child_wait(&event, 1u, SNAG_WAKE_INVALID, 50);
        if (ready < 0) fprintf(stderr, "bounded helper poll: %s\n", strerror(errno));
        assert(ready >= 0);
        ssize_t n = snag_child_read(&child, 0u, bytes + used, sizeof(bytes) - used - 1u);
        if (n > 0)
            used += (size_t)n;
        else if (!n)
            eof = true;
        else
            assert(errno == EAGAIN || errno == EINTR);
    }
    bytes[used] = '\0';
    assert(eof && !strcmp(bytes, "$(touch forbidden)|with spaces|"));
    while (!snag_child_exited(&child) && snag_monotonic_ms() < deadline) (void)snag_sleep_ms(1u);
    assert(snag_child_exited(&child) == 1 && snag_child_reap(&child) == 0 && child.exit_code == 0);
    snag_child_free(&child);
    free(program);
}

#ifdef __APPLE__
static void
test_memory_before_exec(void)
{
    struct snag_child child;
    snag_child_init(&child);
    child.bounded = true;
    child.pid = fork();
    assert(child.pid >= 0);
    if (!child.pid) {
        size_t bytes = (size_t)2176u << 20;
        volatile unsigned char *memory = malloc(bytes);
        assert(memory);
        for (size_t i = 0; i < bytes; i += 4096u) memory[i] = (unsigned char)(i / 4096u);
        assert(raise(SIGSTOP) == 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child.pid, &status, WUNTRACED) == child.pid && WIFSTOPPED(status));
    /* A fork has not started the helper's own image yet. */
    int rc = snag_child_exited(&child);
    snag_child_free(&child);
    assert(rc == 0);
}
#endif

#ifdef __APPLE__
static void
test_direct_memory(const char *program)
{
    char *executable = snag_realpath(program);
    const char *args[] = {executable, "--allocate-memory", NULL};
    char *environment[] = {"PATH=/usr/bin:/bin", NULL};
    struct snag_child child;
    snag_child_init(&child);
    assert(executable && snag_child_spawn_argv(&child, args, "/", environment) == 0);
    snag_child_close_stream(&child, 2u);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    bool ready = false;
    int rc = 0;
    while (snag_monotonic_ms() < deadline && rc >= 0) {
        struct snag_child_event event = {&child, 0u, SNAG_CHILD_READ, 0};
        rc = snag_child_wait(&event, 1u, SNAG_WAKE_INVALID, 50);
        if (rc < 0) break;
        char bytes[32];
        ssize_t n = snag_child_read(&child, 0u, bytes, sizeof(bytes));
        if (n > 0) ready = true;
        rc = snag_child_exited(&child);
        if (rc != 0) break;
    }
    int error = errno;
    snag_child_free(&child);
    free(executable);
    assert(ready && rc < 0 && error == ENOMEM);
}
#endif

static int
cancel_conversion(void *opaque, unsigned int wait)
{
    (void)opaque;
    (void)wait;
    return 2;
}

static void
test_converter_boundary(const char *self)
{
    struct snag_buf output, search;
    char error[256];
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", "convert-XXXXXX");
    char *saved_path = snag_environment("PATH");
    assert(root && mkdtemp(root));
    char *program = snag_realpath(self);
    char *alias = snag_path_join(root, "snag-converter");
    assert(program && alias && symlink(program, alias) == 0);
    snag_buf_init(&search, SNAG_PATH_MAX_BYTES);
    assert(snag_buf_printf(&search, ":relative::%s:%s:", root, saved_path ? saved_path : "") == 0);
    assert(snag_buf_terminate(&search) == 0 && setenv("PATH", (char *)search.data, 1) == 0);
    snag_buf_free(&search);
    snag_buf_init(&output, 128u);
    const char *aliased[] = {"snag-converter", "--converter-argv0-child", NULL};
    assert(snag_convert(aliased, root, &output, NULL, NULL, SNAG_WAKE_INVALID, error,
               sizeof(error)) == 0);
    assert(snag_buf_terminate(&output) == 0 && !strcmp((char *)output.data, "snag-converter"));
    snag_buf_reset(&output);
    const char *args[] = {"printf", "%s", "literal $(touch no); | &", NULL};
    assert(snag_convert(args, root, &output, NULL, NULL, SNAG_WAKE_INVALID, error, sizeof(error)) ==
           0);
    assert(snag_buf_terminate(&output) == 0 && !strcmp((char *)output.data, args[2]));
    snag_buf_reset(&output);
    const char *env[] = {"env", NULL};
    assert(setenv("SNAJ_TEST_SECRET", "must-not-reach-converter", 1) == 0);
    /* Tiny bound fails atomically even if the child supplied a partial result. */
    assert(
        snag_convert(env, root, &output, NULL, NULL, SNAG_WAKE_INVALID, error, sizeof(error)) < 0);
    assert(output.len == 0u);
    snag_buf_free(&output);
    snag_buf_init(&output, 8192u);
    assert(
        snag_convert(env, root, &output, NULL, NULL, SNAG_WAKE_INVALID, error, sizeof(error)) == 0);
    assert(snag_buf_terminate(&output) == 0 && !strstr((char *)output.data, "SNAJ_TEST_SECRET"));
    assert(strstr((char *)output.data, root));
    size_t retained = output.len;
    assert(snag_convert(args, root, &output, cancel_conversion, NULL, SNAG_WAKE_INVALID, error,
               sizeof(error)) == 2 &&
           output.len == retained);
    const char *missing[] = {"snajpagent-nonexistent-converter", NULL};
    assert(snag_convert(
               missing, root, &output, NULL, NULL, SNAG_WAKE_INVALID, error, sizeof(error)) < 0 &&
           output.len == retained);
    assert(unsetenv("SNAJ_TEST_SECRET") == 0);
    assert(saved_path ? setenv("PATH", saved_path, 1) == 0 : unsetenv("PATH") == 0);
    assert(unlink(alias) == 0);
    assert(rmdir(root) == 0);
    snag_buf_free(&output);
    free(root);
    free(saved_path);
    free(alias);
    free(program);
}

static struct {
    char handle[SNAG_ID_HEX_LEN + 1u];
    struct snag_buf streams[2];
} output_journal[128];
static size_t output_count;
static bool fail_output;
static int writes_before_failure = -1;

static size_t
output_index(const char *handle)
{
    size_t i;
    for (i = 0u; i < output_count; ++i)
        if (!strcmp(output_journal[i].handle, handle)) return i;
    assert(i < 128u);
    memcpy(output_journal[i].handle, handle, sizeof(output_journal[i].handle));
    for (unsigned int s = 0u; s < 2u; ++s)
        snag_buf_init(&output_journal[i].streams[s], 4u * 1024u * 1024u);
    ++output_count;
    return i;
}

static int
retain_output(void *opaque, const char *handle, unsigned int stream, uint64_t offset,
    const void *bytes, size_t len, char *error, size_t error_size)
{
    (void)opaque;
    if (fail_output || writes_before_failure == 0) {
        return snag_fail(error, error_size, ENOSPC, "fixture output journal unavailable");
    }
    if (writes_before_failure > 0) --writes_before_failure;
    struct snag_buf *out = &output_journal[output_index(handle)].streams[stream];
    assert(offset == out->len);
    return snag_buf_append(out, bytes, len);
}

static int
read_output(void *opaque, const char *handle, unsigned int stream, uint64_t from, uint64_t to,
    struct snag_buf *out)
{
    (void)opaque;
    struct snag_buf *source = &output_journal[output_index(handle)].streams[stream];
    assert(from <= to && to <= source->len);
    size_t len = (size_t)(to - from);
    if (!len) return 0;
    if (len <= out->max) return snag_buf_append(out, source->data + from, len);
    size_t head = out->max / 2u, tail = out->max - head;
    return snag_buf_append(out, source->data + from, head) < 0 ||
                   snag_buf_append(out, source->data + to - tail, tail) < 0
               ? -1
               : 0;
}

static json_t *
close_command(const char *handle)
{
    json_t *result = NULL;
    char error[256] = {0};
    int rc = snag_tools_close_managed(handle, false, NULL, NULL, -1, &result, error, sizeof(error));
    if (rc == 0) snag_tools_collected(handle);
    if (rc != 0) fprintf(stderr, "close command: %s\n", error);
    assert(rc == 0 && result && snag_tool_result_valid(result) == 0);
    return result;
}

static json_t *
call_args_yield(
    const char *command, const char *workdir, int timeout_ms, int yield_ms, const char *stdin_text)
{
    return checked_json(json_pack("{s:s,s:s,s:o,s:I,s:n,s:o}", "command", command, "workdir",
        workdir, "timeout_ms", timeout_ms < 0 ? json_null() : json_integer(timeout_ms), "yield_ms",
        (json_int_t)(yield_ms), "max_output_bytes", "stdin",
        stdin_text ? json_string(stdin_text) : json_null()));
}

static void
make_call(struct snag_response_graph *graph, const char *command, const char *workdir,
    int timeout_ms, const char *stdin_text)
{
    json_t *args = call_args_yield(command, workdir, timeout_ms, 0, stdin_text);
    assert(args != NULL);
    assert(snag_json_set_new(args, "pty", json_false()) == 0);
    *graph = (struct snag_response_graph){0};
    assert(snag_response_graph_set_provider_id(graph, "resp_tool_test") == 0);
    assert(snag_response_graph_add_call(
               graph, "item_tool_test", "call_tool_test", "exec_command", args) == 0);
}

static json_t *
run_call(struct snag_response_graph *graph, struct snag_config *config, const char *workspace,
    const char *secret, snag_tool_pump_fn pump, void *opaque)
{
    struct snag_credential credential;
    struct snag_response_item call = snag_response_graph_item(graph, 0u);
    json_t *result = NULL;
    char error[256] = {0};

    snag_credential_clear(&credential);
    if (secret) {
        credential.len = strlen(secret);
        assert(credential.len <= SNAG_CREDENTIAL_MAX);
        memcpy(credential.value, secret, credential.len + 1u);
    }
    int rc = snag_tools_run(
        &call, config, &credential, workspace, pump, opaque, -1, &result, error, sizeof(error));
    if (rc != 0) fprintf(stderr, "%s tool error: %s errno=%d\n", call.name, error, errno);
    assert(rc == 0);
    assert(result != NULL);
    assert(snag_tool_result_valid(result) == 0);
    snag_response_graph_free(graph);
    snag_config_free(config);
    return result;
}

static json_t *
run_command_full(const char *command, int timeout_ms, const char *secret, const char *stdin_text,
    snag_tool_pump_fn pump, void *pump_opaque, int selected_limit, uint32_t ceiling)
{
    char cwd[4096];
    struct snag_config config;
    struct snag_response_graph graph;

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    snag_config_init(&config);
    assert(config.shell != NULL);
    config.default_timeout_ms = 0;
    config.max_timeout_ms = 5000;
    config.tool_output_bytes = ceiling;
    make_call(&graph, command, cwd, timeout_ms, stdin_text);
    struct snag_response_item call = snag_response_graph_item(&graph, 0u);
    if (selected_limit >= 0)
        assert(json_object_set_new(
                   call.arguments, "max_output_bytes", json_integer(selected_limit)) == 0);
    json_t *result = run_call(&graph, &config, cwd, secret, pump, pump_opaque);
    assert(json_integer_value(json_object_get(result, "max_output_tokens")) ==
           (selected_limit >= 0 && (uint32_t)selected_limit < ceiling ? (uint32_t)selected_limit
                                                                      : ceiling));
    return result;
}

static json_t *
run_tool_with_wait(
    const char *name, json_t *args, snag_tool_pump_fn pump, void *pump_opaque, uint32_t max_wait_ms)
{
    char cwd[4096];
    struct snag_config config;

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    snag_config_init(&config);
    config.default_timeout_ms = 1000;
    config.default_yield_ms = 1000;
    config.max_wait_ms = max_wait_ms;
    config.max_timeout_ms = 5000;
    struct snag_response_graph graph = {0};
    assert(snag_response_graph_set_provider_id(&graph, "resp_managed_test") == 0);
    assert(snag_response_graph_add_call(
               &graph, "item_managed_test", "call_managed_test", name, args) == 0);
    return run_call(&graph, &config, cwd, NULL, pump, pump_opaque);
}

static json_t *
run_tool_with_args(const char *name, json_t *args)
{
    return run_tool_with_wait(name, args, NULL, NULL, 60000u);
}

static json_t *
run_managed_exec(const char *command, int timeout_ms, int yield_ms)
{
    char cwd[4096];
    json_t *args;

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    args = call_args_yield(command, cwd, timeout_ms, yield_ms, NULL);
    assert(snag_json_set_new(args, "pty", json_false()) == 0);
    return run_tool_with_args("exec_command", args);
}

static json_t *
run_write_stdin_call(
    const char *handle, const char *data, bool eof, int yield_ms, int max_output_bytes)
{
    json_t *args = checked_json(json_pack("{s:s,s:s,s:o,s:b,s:I,s:o}", "handle", handle, "data",
        data, "eof", eof ? json_true() : json_false(), "terminate", 0, "yield_ms",
        (json_int_t)(yield_ms), "max_output_bytes",
        max_output_bytes < 0 ? json_null() : json_integer(max_output_bytes)));
    return run_tool_with_args("write_stdin", args);
}

static void
sleep_ms(unsigned int ms)
{
    struct timespec remaining;

    remaining.tv_sec = ms / 1000u;
    remaining.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&remaining, &remaining) < 0 && errno == EINTR);
}

static void
test_apply_patch_rejects_null_result(void)
{
    char error[256] = {0};

    errno = 0;
    assert(snag_tools_apply_patch(NULL, NULL, NULL, error, sizeof(error)) < 0);
    assert(errno == EINVAL);
    assert(strstr(error, "result destination") != NULL);
}

static json_int_t
json_int_member(const json_t *object, const char *key)
{
    json_t *value = json_object_get(object, key);
    assert(json_is_integer(value));
    return json_integer_value(value);
}

static int
delay_once_pump(void *opaque, unsigned int timeout_ms)
{
    bool *delayed = opaque;
    struct timespec remaining = {0, 100000000L};

    (void)timeout_ms;
    if (*delayed) return 0;
    while (nanosleep(&remaining, &remaining) < 0 && errno == EINTR);
    *delayed = true;
    return 0;
}

static int
handoff_once_pump(void *opaque, unsigned int timeout_ms)
{
    bool *requested = opaque;

    (void)timeout_ms;
    if (*requested) return 0;
    *requested = true;
    return 1;
}

static void
test_managed_process_hands_off_on_steering(void)
{
    char cwd[4096];
    json_t *args;
    json_t *result;
    const char *handle;
    uint64_t started = snag_time_ms();
    bool requested = false;

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    args = call_args_yield("sleep 2", cwd, 4000, 0, NULL);
    assert(snag_json_set_new(args, "pty", json_false()) == 0);
    result = run_tool_with_wait("exec_command", args, handoff_once_pump, &requested, 60000u);
    assert(requested);
    assert(snag_time_ms() - started < 1000u);
    assert(strcmp(snag_json_string(result, "status"), "running") == 0);
    assert(strcmp(snag_json_string(result, "reason"), "steering_handoff") == 0);
    assert(strstr(snag_json_string(result, "model_text"), "steering arrived") != NULL);
    handle = snag_json_string(result, "handle");
    assert(handle != NULL);
    json_t *closed = close_command(handle);
    assert(json_integer_value(json_object_get(closed, "max_output_tokens")) == 6000);
    json_decref(closed);
    json_decref(result);
}

static void
test_command_output_limit_selection(void)
{
    static const int requests[] = {-1, 1, 123, 6789, 6790, INT32_MAX};
    for (size_t i = 0u; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        json_t *result =
            run_command_full("printf unchanged", 1000, NULL, NULL, NULL, NULL, requests[i], 6789u);

        json_t *ref = json_object_get(result, "output_ref");
        struct snag_buf *full =
            &output_journal[output_index(snag_json_string(ref, "handle"))].streams[0];
        assert(full->len == 9u && !memcmp(full->data, "unchanged", 9u));
        assert(json_int_member(json_object_get(result, "stdout"), "original_bytes") == 9);
        const char *notice =
            strstr(snag_json_string(result, "model_text"), "Requested max_output_bytes=");
        assert((notice != NULL) == (requests[i] > 6789));
        if (notice) assert(strstr(notice, "applied max_output_bytes=6789"));
        json_decref(result);
    }
}

static void
test_managed_output_ceiling(void)
{
    json_t *started = run_managed_exec("read line; printf '%s' \"$line\"", 5000, 1);
    const char *handle = snag_json_string(started, "handle");
    static const int requests[] = {-1, 42, 6000, 6001};

    assert(handle != NULL);
    for (size_t i = 0u; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        json_t *result = run_write_stdin_call(handle, "", false, 1, requests[i]);
        assert(strcmp(snag_json_string(result, "status"), "running") == 0);
        assert(json_integer_value(json_object_get(result, "max_output_tokens")) ==
               (requests[i] == 42 ? 42 : 6000));
        const char *notice =
            strstr(snag_json_string(result, "model_text"), "Requested max_output_bytes=");
        assert((notice != NULL) == (requests[i] > 6000));
        if (notice) assert(strstr(notice, "applied max_output_bytes=6000"));
        json_decref(result);
    }
    json_t *closed = close_command(handle);
    assert(json_integer_value(json_object_get(closed, "max_output_tokens")) == 6000);
    json_decref(closed);
    json_decref(started);
}

static void
test_command_output_limit_is_optional_and_positive(void)
{
    char cwd[4096];
    struct snag_config config;
    struct snag_credential credential;
    struct snag_response_graph graph;
    json_t *result = NULL;
    char error[256] = {0};

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    snag_config_init(&config);
    snag_credential_clear(&credential);
    make_call(&graph, "printf never-run", cwd, 1000, NULL);
    struct snag_response_item call = snag_response_graph_item(&graph, 0u);
    for (unsigned int i = 0u; i < 2u; ++i) {
        if (!i)
            assert(json_object_del(call.arguments, "max_output_bytes") == 0);
        else
            assert(json_object_set_new(call.arguments, "max_output_bytes", json_integer(0)) == 0);
        result = NULL;
        assert(snag_tools_run(&call, &config, &credential, cwd, NULL, NULL, -1, &result, error,
                   sizeof(error)) == 0);
        assert(!strcmp(snag_json_string(result, "status"), i ? "not_run" : "succeeded"));
        json_decref(result);
        result = snag_tool_result_terminal(false, "invalid arguments");
        assert(result != NULL);
        config.tool_output_bytes = 123u;
        assert(snag_tools_attach_output_limit(&call, config.tool_output_bytes,
            (struct snag_token_calibration){0}, result) == 0);
        assert(json_integer_value(json_object_get(result, "max_output_tokens")) == 123);
        json_decref(result);
    }
    snag_response_graph_free(&graph);
    snag_config_free(&config);
}

static void
test_approximate_output_limits(void)
{
    const char *valid[] = {
        "{\"command\":\"printf retained\",\"max_output_approx_tokens\":100}",
        "{\"command\":\"printf retained\",\"max_output_approx_tokens\":3000}",
        "{\"command\":\"printf retained\",\"max_output_approx_tokens\":null}",
        "{\"command\":\"printf retained\",\"max_output_approx_tokens\":1000000000}"};
    for (size_t i = 0u; i < sizeof(valid) / sizeof(valid[0]); ++i) {
        json_t *args = json_loads(valid[i], 0, NULL);
        assert(args);
        json_t *result = run_tool_with_args("exec_command", args);
        assert(!strcmp(snag_json_string(result, "status"), "succeeded"));
        assert(json_int_member(result, "max_output_tokens") == (i ? 6000 : 400));
        const char *text = snag_json_string(result, "model_text");
        assert(strstr(text, "retained"));
        assert((strstr(text, "Requested max_output_approx_tokens=") != NULL) ==
               (i == 1u || i == 3u));
        json_decref(result);
    }
    const char *invalid[] = {
        "{\"max_output_approx_tokens\":0}", "{\"max_output_approx_tokens\":4000000001}",
"{\"max_output_approx_tokens\":\"100\"}",
        "{\"max_output_bytes\":null,\"max_output_approx_tokens\":null}",
        "{\"max_output_approx_tokens\":1,\"max_output_bytes\":4}",
        "{\"max_output_bytes\":4,\"max_output_approx_tokens\":1}"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        json_t *args = json_loads(invalid[i], 0, NULL);
        assert(args && !json_object_set_new(args, "command", json_string("printf never-run")));
        json_t *result = run_tool_with_args("exec_command", args);
        assert(!strcmp(snag_json_string(result, "status"), "not_run"));
        assert(!strstr(snag_json_string(result, "model_text"), "Process exited"));
        json_decref(result);
    }
    json_t *started = run_managed_exec("read line; printf '%s' \"$line\"", 5000, 1);
    const char *handle = snag_json_string(started, "handle");
    assert(handle);
    json_t *result = run_tool_with_args("write_stdin", json_pack("{s:s,s:i,s:i}",
        "handle", handle, "yield_ms", 1, "max_output_approx_tokens", 100));
    assert(!strcmp(snag_json_string(result, "status"), "running"));
    assert(json_int_member(result, "max_output_tokens") == 400);
    json_decref(result);
    result = run_tool_with_args("write_stdin", json_pack("{s:s,s:i,s:i}",
        "handle", handle, "yield_ms", 1, "max_output_approx_tokens", 3000));
    assert(json_int_member(result, "max_output_tokens") == 6000);
    assert(strstr(snag_json_string(result, "model_text"),
        "Requested max_output_approx_tokens=3000"));
    json_decref(result);
    json_decref(close_command(handle));
    json_decref(started);
}

static void
test_calibrated_output_limits(void)
{
    const char *keys[] = {"max_output_tokens", "max_output_approx_tokens", "max_output_bytes"};
    struct snag_token_calibration density = {3000u, 2000u, 1u};
    struct snag_output_limit limit;
    char error[256] = {0}, cwd[4096];
    assert(getcwd(cwd, sizeof(cwd)));
    assert(snag_token_bytes(0u, density) == 0u);
    assert(snag_token_bytes(3u, density) == 4u);
    assert(snag_token_bytes(UINT64_MAX, density) == UINT64_MAX);
    assert(snag_token_bytes(UINT64_MAX, (struct snag_token_calibration){0}) == UINT64_MAX);
    assert(snag_token_bytes(1u, (struct snag_token_calibration){1u, 10u, 1u}) == 1u);
    for (size_t i = 0u; i < 3u; ++i) {
        struct snag_config config;
        snag_config_init(&config);
        struct snag_execution_config execution;
        assert(!snag_config_resolve_execution(&config, "p", "m", &execution, error, sizeof(error)));
        snag_execution_calibrate(&execution, density);
        struct snag_response_graph graph;
        make_call(&graph, "printf calibrated", cwd, 1000, NULL);
        struct snag_response_item call = snag_response_graph_item(&graph, 0u);
        assert(!json_object_del(call.arguments, "max_output_bytes"));
        assert(!json_object_set_new(call.arguments, keys[i], json_integer(101)));
        assert(snag_tools_output_limit(call.arguments, 1000u, density, &limit,
            error, sizeof(error)));
        assert(limit.bytes == (i == 2u ? 101u : 151u));
        assert(snag_tools_output_limit(call.arguments, 100u, density, &limit,
            error, sizeof(error)));
        assert(limit.bytes == 100u && limit.requested_bytes == (i == 2u ? 101u : 151u));
        struct snag_credential credential;
        snag_credential_clear(&credential);
        json_t *result = NULL;
        assert(!snag_tools_start_execution(&call, &config, &execution, config.shell,
            &credential, cwd, &result, error, sizeof(error)));
        assert(!result);
        uint64_t deadline = snag_monotonic_ms() + 5000u;
        while (!snag_tools_ready(call.call_id) && snag_monotonic_ms() < deadline)
            assert(!snag_tools_service(10, -1, error, sizeof(error)));
        assert(snag_tools_ready(call.call_id));
        assert(!snag_tools_collect(call.call_id, NULL, &result, error, sizeof(error)));
        assert(result && !snag_tool_result_valid(result));
        assert(json_int_member(result, "max_output_tokens") == (i == 2u ? 101 : 151));
        assert(strstr(snag_json_string(result, "model_text"), "calibrated"));
        snag_tools_collected(call.call_id);
        json_decref(result);
        snag_response_graph_free(&graph);
        snag_config_free(&config);
    }
}

static void
test_stdin_uses_blocking_child_fd(void)
{
    bool delayed = false;
    json_t *result =
        run_command_full("cat", 1000, NULL, "hello", delay_once_pump, &delayed, -1, 4000u);

    assert(delayed);
    assert(strcmp(snag_json_string(result, "status"), "succeeded") == 0);
    assert(strcmp(snag_json_string(json_object_get(result, "stdout"), "retained"), "hello") == 0);
    json_decref(result);
}

static void
test_managed_process_accepts_repeated_write_stdin(void)
{
    json_t *result = run_managed_exec("printf 'ready\\n'; IFS= read -r a; printf 'first:%s\\n' "
                                      "\"$a\"; IFS= read -r b; printf 'second:%s\\n' \"$b\"",
        5000, 100);
    const char *handle;
    json_t *next;
    json_t *done;

    assert(strcmp(snag_json_string(result, "status"), "running") == 0);
    handle = snag_json_string(result, "handle");
    assert(handle != NULL && snag_hex_is_lower(handle, SNAG_ID_HEX_LEN));
    next = run_write_stdin_call(handle, "one\n", false, 50, -1);
    assert(strcmp(snag_json_string(next, "status"), "running") == 0);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (!strstr(snag_json_string(json_object_get(next, "stdout"), "retained"), "first:one")) {
        /* A running reply can precede the child's first output. Consume it
         * before the second write so the no-replay assertions stay meaningful. */
        assert(snag_monotonic_ms() < deadline);
        json_decref(next);
        next = run_write_stdin_call(handle, "", false, 50, -1);
        assert(strcmp(snag_json_string(next, "status"), "running") == 0);
    }
    done = run_write_stdin_call(handle, "two\n", true, 5000, -1);
    assert(strcmp(snag_json_string(done, "status"), "succeeded") == 0);
    assert(
        strstr(snag_json_string(json_object_get(next, "stdout"), "retained"), "first:one") != NULL);
    assert(
        strstr(snag_json_string(json_object_get(done, "stdout"), "retained"), "first:one") == NULL);
    assert(strstr(snag_json_string(json_object_get(done, "stdout"), "retained"), "second:two") !=
           NULL);
    json_decref(done);
    json_decref(next);
    json_decref(result);
}

static void
test_wait_limit_and_pending_termination(void)
{
    char cwd[4096], handle[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    /* Ignore TERM so the test observes an actually pending termination. */
    json_t *args = call_args_yield(
        "trap '' TERM; printf ready; while :; do sleep 1; done", cwd, 5000, 0, NULL);
    assert(snag_json_set_new(args, "pty", json_false()) == 0);
    json_t *result = run_tool_with_wait("exec_command", args, NULL, NULL, 100u);
    assert(!strcmp(snag_json_string(result, "status"), "running"));
    assert(!strcmp(snag_json_string(result, "reason"), "wait_timeout"));
    assert(strstr(snag_json_string(result, "model_text"), "max_wait_ms=100"));
    assert(snag_strcpy(handle, sizeof(handle), snag_json_string(result, "handle")));
    json_decref(result);
    /* Repeated waits reset the budget and preserve the same process. */
    args = json_pack("{s:s,s:s,s:b,s:b,s:i}", "handle", handle, "data", "", "eof", 0, "terminate",
        0, "yield_ms", 100);
    assert(snag_json_set_new(args, "max_output_bytes", json_null()) == 0);
    result = run_tool_with_wait("write_stdin", args, NULL, NULL, 100u);
    const char *reason = snag_json_string(result, "reason");
    assert(reason && !strcmp(reason, "wait_timeout"));
    assert(!strcmp(snag_json_string(result, "handle"), handle));
    json_decref(result);
    args = json_pack("{s:s,s:s,s:b,s:b,s:i}", "handle", handle, "data", "", "eof", 0, "terminate",
        1, "yield_ms", 0);
    assert(snag_json_set_new(args, "max_output_bytes", json_null()) == 0);
    uint64_t began = snag_monotonic_ms();
    result = run_tool_with_wait("write_stdin", args, NULL, NULL, 100u);
    assert(snag_monotonic_ms() - began < 1500u);
    assert(!strcmp(snag_json_string(result, "status"), "running"));
    reason = snag_json_string(result, "reason");
    assert(reason && !strcmp(reason, "wait_timeout"));
    assert(!strcmp(snag_json_string(result, "handle"), handle));
    assert(strstr(snag_json_string(result, "model_text"), "Termination was already requested"));
    json_decref(result);
    /* An operator handoff wins over the timer while closing. */
    assert(snag_tools_collect(handle, "operator_yield", &result, error, sizeof(error)) == 0);
    assert(snag_tool_result_valid(result) == 0);
    assert(!strcmp(snag_json_string(result, "reason"), "operator_yield"));
    assert(strstr(snag_json_string(result, "model_text"), "operator requested /yield"));
    assert(strstr(snag_json_string(result, "model_text"), "Termination was already requested"));
    json_decref(result);
    snag_tools_collected(handle);
    assert(snag_tools_close_managed(handle, false, NULL, NULL, -1, &result, error, sizeof(error)) ==
           0);
    assert(strcmp(snag_json_string(result, "status"), "running"));
    json_decref(result);
}

static void
test_managed_process_close_returns_terminal_result(void)
{
    json_t *result = run_managed_exec("printf 'ready\n'; sleep 5", 5000, 100);
    const char *handle;
    const char *status;

    assert(strcmp(snag_json_string(result, "status"), "running") == 0);
    handle = snag_json_string(result, "handle");
    assert(handle != NULL && snag_hex_is_lower(handle, SNAG_ID_HEX_LEN));
    json_t *closed = close_command(handle);
    assert(json_integer_value(json_object_get(closed, "max_output_tokens")) == 6000);
    status = snag_json_string(closed, "status");
    assert(strcmp(status, "running") != 0);
    assert(json_is_null(json_object_get(closed, "handle")));
    json_decref(closed);
    json_decref(result);
}

static void
test_managed_close_kills_process_family(void)
{
    const char *tmp = getenv("TMPDIR");
    char *dir = snag_path_join(tmp ? tmp : "/tmp", "snajpagent-patch-test-XXXXXX");
    char marker[4096];
    char command[8192];
    json_t *result;
    const char *handle;

    assert(dir && mkdtemp(dir) != NULL);
    int n = snprintf(marker, sizeof(marker), "%s/%s", dir, "managed-leaked.txt");
    assert(n > 0 && (size_t)n < sizeof(marker));
    assert(snprintf(command, sizeof(command), "(sleep 0.25; printf leaked > '%s') & wait", marker) >
           0);
    result = run_managed_exec(command, 5000, 50);
    assert(strcmp(snag_json_string(result, "status"), "running") == 0);
    handle = snag_json_string(result, "handle");
    assert(handle != NULL && snag_hex_is_lower(handle, SNAG_ID_HEX_LEN));
    json_t *closed = close_command(handle);
    sleep_ms(500);
    assert(access(marker, F_OK) < 0 && errno == ENOENT);
    json_decref(closed);
    json_decref(result);
    assert(rmdir(dir) == 0);
    free(dir);
}

static void
test_provider_secret_redacted(const char *command)
{
    json_t *result =
        run_command_full(command, 1000, "secret-value-for-test", NULL, NULL, NULL, -1, 6000u);
    const char *retained = snag_json_string(json_object_get(result, "stdout"), "retained");
    assert(strstr(retained, "secret-value-for-test") == NULL);
    assert(strstr(retained, "<redacted:secret>") != NULL);
    json_decref(result);
}

static void
test_provider_secret_removed_from_environment(void)
{
    json_t *result;
    setenv("OPENAI_API_KEY", "secret-value-for-test", 1);
    result =
        run_command_full("printf ${OPENAI_API_KEY-unset}", 1000, NULL, NULL, NULL, NULL, -1, 6000u);
    assert(strcmp(snag_json_string(json_object_get(result, "stdout"), "retained"), "unset") == 0);
    unsetenv("OPENAI_API_KEY");
    json_decref(result);
}

static void
test_all_provider_secrets_removed_and_redacted(void)
{
    char cwd[4096];
    struct snag_config config;
    struct snag_credential credential;
    struct snag_response_graph graph;
    json_t *result = NULL;
    const char *retained;
    char error[256] = {0};

    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    snag_config_init(&config);
    snag_config_provider_init(&config.providers[1], "second");
    config.provider_count = 2u;
    assert(snprintf(config.providers[1].name, sizeof(config.providers[1].name), "second") > 0);
    assert(snag_secret_source_parse(&config.providers[1].api_key, "${SECOND_PROVIDER_KEY}", NULL,
               error, sizeof(error)) == 0);
    assert(setenv("SECOND_PROVIDER_KEY", "second-provider-secret", 1) == 0);
    snag_credential_clear(&credential);
    make_call(
        &graph, "printf \"${SECOND_PROVIDER_KEY-unset}:second-provider-secret\"", cwd, 1000, NULL);
    struct snag_response_item call = snag_response_graph_item(&graph, 0u);
    assert(snag_tools_run(&call, &config, &credential, cwd, NULL, NULL, -1, &result, error,
               sizeof(error)) == 0);
    retained = snag_json_string(json_object_get(result, "stdout"), "retained");
    assert(strcmp(retained, "unset:<redacted:secret>") == 0);
    assert(unsetenv("SECOND_PROVIDER_KEY") == 0);
    json_decref(result);
    snag_response_graph_free(&graph);
    snag_config_free(&config);
}

static void
test_secret_snapshot_rotation(void)
{
    struct snag_config config;
    struct snag_secret_set secrets = {0};
    char error[256] = {0};
    static const char body[] = "{\"text\":\"old-protected new-protected literal-protected\"}";

    snag_config_init(&config);
    assert(snag_config_add_secret(&config, "${SNAG_ROTATING_SECRET}", NULL, error, sizeof(error)) ==
           0);
    assert(
        snag_config_add_secret(&config, "\"literal-protected\"", NULL, error, sizeof(error)) == 0);
    assert(setenv("SNAG_ROTATING_SECRET", "old-protected", 1) == 0);
    assert(snag_secret_set_build(&secrets, &config, NULL, error, sizeof(error)) == 0);
    assert(setenv("SNAG_ROTATING_SECRET", "new-protected", 1) == 0);
    assert(snag_secret_set_build(&secrets, &config, NULL, error, sizeof(error)) == 0);
    snag_config_free(&config);
    assert(unsetenv("SNAG_ROTATING_SECRET") == 0);
    struct snag_buf result = {.max = 4096u};
    assert(snag_wire_json_redact((const unsigned char *)body, strlen(body), &secrets.wire, &result,
               error, sizeof(error)) == 0);
    assert(snag_buf_terminate(&result) == 0);
    assert(!strstr((const char *)result.data, "old-protected"));
    assert(!strstr((const char *)result.data, "new-protected"));
    assert(!strstr((const char *)result.data, "literal-protected"));
    {
        json_t *native = snag_tool_result_terminal(true, "old-protected literal-protected");
        assert(native && json_object_set_new(native, "content",
                             json_pack("[{s:s,s:s}]", "type", "input_text", "text",
                                 "new-protected old-protected extracted document")) == 0);
        assert(native && snag_secret_result(&secrets, native, error, sizeof(error)) == 0);
        const char *derived =
            snag_json_string(json_array_get(json_object_get(native, "content"), 0), "text");
        assert(derived && strstr(derived, "extracted document") &&
               strstr(derived, "<redacted:secret>"));
        assert(!strstr(derived, "new-protected") && !strstr(derived, "old-protected"));
        assert(strcmp(snag_json_string(native, "status"), "succeeded") == 0);
        assert(strstr(snag_json_string(native, "model_text"), "<redacted:secret>"));
        assert(!strstr(snag_json_string(native, "model_text"), "old-protected"));
        json_decref(native);
    }
    snag_buf_free(&result);
    snag_secret_set_free(&secrets);
    snag_config_init(&config);
    assert(snag_config_add_secret(&config, "${SNAG_ROTATING_SECRET}", NULL, error, sizeof(error)) ==
           0);
    assert(snag_secret_set_build(&secrets, &config, NULL, error, sizeof(error)) < 0);
    snag_secret_set_free(&secrets);
    snag_config_free(&config);
}

static void
test_process_capacity_and_ready_collection(void)
{
    enum { slots = 40u };
    struct snag_config config;
    struct snag_credential credential;
    struct snag_response_graph graph;
    char cwd[4096], error[256] = {0}, handles[slots][SNAG_ID_HEX_LEN + 1u];
    snag_config_init(&config);
    config.max_parallel_commands = slots;
    config.default_timeout_ms = 0;
    snag_credential_clear(&credential);
    assert(getcwd(cwd, sizeof(cwd)));
    for (size_t i = 0u; i < slots; ++i) {
        uint32_t yield;
        json_t *result = NULL;
        make_call(&graph, "printf slot", cwd, -1, NULL);
        struct snag_response_item call = snag_response_graph_item(&graph, 0u);
        /* Reloaded defaults do not replace the admitted turn's slot limit. */
        config.max_parallel_commands = 1u;
        assert(snag_tools_prepare(&call, &config, cwd, slots, handles[i], &yield, &result) == 0);
        assert(
            snag_tools_start(&call, &config, &credential, cwd, &result, error, sizeof(error)) == 0);
        assert(!result);
        snag_response_graph_free(&graph);
    }
    /* All 40 shell loaders share a single CPU on some targets. Budget the
     * existing per-child allowance across the batch; this tests slot ownership,
     * not command timeout enforcement. Keep all children started concurrently. */
    uint64_t deadline = snag_monotonic_ms() + 3000u * slots;
    while (snag_tools_busy()) {
        assert(snag_monotonic_ms() < deadline);
        assert(snag_tools_service(10, -1, error, sizeof(error)) == 0);
    }
    /* Exited/uncollected jobs still consume all slots. */
    char unused[SNAG_ID_HEX_LEN + 1u];
    uint32_t yield;
    json_t *result = NULL;
    make_call(&graph, "printf forbidden", cwd, 1000, NULL);
    struct snag_response_item call = snag_response_graph_item(&graph, 0u);
    assert(snag_tools_prepare(
               &call, &config, cwd, config.max_parallel_commands, unused, &yield, &result) == 1);
    assert(!strcmp(snag_json_string(result, "reason"), "process_limit"));
    json_decref(result);
    snag_response_graph_free(&graph);
    for (size_t i = slots; i > 0u; --i) {
        result = NULL;
        assert(snag_tools_collect(handles[i - 1u], NULL, &result, error, sizeof(error)) == 0);
        assert(snag_tool_result_valid(result) == 0);
        assert(!strcmp(snag_json_string(result, "status"), "succeeded"));
        assert(!strcmp(snag_json_string(json_object_get(result, "stdout"), "retained"), "slot"));
        snag_tools_collected(handles[i - 1u]);
        json_decref(result);
    }
    snag_config_free(&config);
}

struct input_steering {
    unsigned int calls;
    uint64_t delivered_at;
};

static int
steer_after_input(void *opaque, unsigned int timeout_ms)
{
    struct input_steering *steering = opaque;
    (void)timeout_ms;
    if (++steering->calls != 3u) return 0;
    steering->delivered_at = snag_monotonic_ms();
    return 1;
}

static void
test_steering_with_blocked_stdin(void)
{
    char *input = malloc(1024u * 1024u + 1u);
    struct input_steering steering = {0};
    assert(input);
    memset(input, 'x', 1024u * 1024u);
    input[1024u * 1024u] = '\0';
    json_t *result =
        run_command_full("sleep 5", 5000, NULL, input, steer_after_input, &steering, -1, 6000u);
    free(input);
    /* Time the delivered steer, excluding the 1 MiB JSON fixture setup. */
    assert(steering.calls == 3u && steering.delivered_at != 0u);
    assert(snag_monotonic_ms() - steering.delivered_at < 1000u);
    assert(!strcmp(snag_json_string(result, "status"), "running"));
    json_t *ref = json_object_get(result, "output_ref");
    assert(json_int_member(ref, "stdin_accepted") == 1024 * 1024);
    assert(json_int_member(ref, "stdin_pending") > 0);
    const char *handle = snag_json_string(result, "handle");
    json_t *rejected = run_write_stdin_call(handle, "duplicate", false, 0, -1);
    assert(!strcmp(snag_json_string(rejected, "reason"), "stdin_busy"));
    json_decref(rejected);
    json_t *closed = run_tool_with_args(
        "write_stdin", checked_json(json_pack("{s:s,s:s,s:b,s:b,s:i,s:n}", "handle", handle, "data",
                           "", "eof", 0, "terminate", 1, "yield_ms", 0, "max_output_bytes")));
    assert(strcmp(snag_json_string(closed, "status"), "running"));
    assert(json_int_member(json_object_get(closed, "output_ref"), "stdin_pending") == 0);
    json_decref(closed);
    json_decref(result);
}

static void
test_output_journal_recovery(unsigned int expanded)
{
    struct snag_config config;
    struct snag_credential credential;
    struct snag_response_graph graph;
    char cwd[4096], handle[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    snag_config_init(&config);
    snag_credential_clear(&credential);
    assert(getcwd(cwd, sizeof(cwd)));
    assert(!snag_config_add_secret(&config,
        expanded ? "\"x\"" : "\"never-value-to-redact-0123456789\"", NULL, error, sizeof(error)));
    if (expanded == 2u) {
        char secret[8196];
        memset(secret, 'z', sizeof(secret));
        secret[0] = secret[sizeof(secret) - 2u] = '"';
        secret[sizeof(secret) - 1u] = '\0';
        assert(!snag_config_add_secret(&config, secret, NULL, error, sizeof(error)));
    }
    uint32_t yield;
    json_t *result = NULL;
    make_call(&graph, expanded ? "printf '%8192s' '' | tr ' ' x" : "printf buffered-output", cwd,
        5000, NULL);
    struct snag_response_item call = snag_response_graph_item(&graph, 0u);
    assert(!snag_tools_prepare(
        &call, &config, cwd, config.max_parallel_commands, handle, &yield, &result));
    assert(!snag_tools_start(&call, &config, &credential, cwd, &result, error, sizeof(error)));
    snag_response_graph_free(&graph);
    writes_before_failure = expanded ? 1 : 0;
    uint64_t deadline = snag_monotonic_ms() + 2000u;
    while (!snag_tools_service(10, -1, error, sizeof(error)))
        assert(snag_monotonic_ms() < deadline);
    assert(errno == ENOSPC);
    assert(!strcmp(error, "fixture output journal unavailable"));
    writes_before_failure = -1;
    while (!snag_tools_ready(handle)) {
        assert(snag_monotonic_ms() < deadline);
        assert(!snag_tools_service(10, -1, error, sizeof(error)));
    }
    assert(!snag_tools_collect(handle, NULL, &result, error, sizeof(error)));
    struct snag_buf *out = &output_journal[output_index(handle)].streams[0];
    if (expanded) {
        const char marker[] = "<redacted:secret>";
        assert(out->len == 8192u * (sizeof(marker) - 1u));
        for (size_t i = 0u; i < out->len; i += sizeof(marker) - 1u)
            assert(!memcmp(out->data + i, marker, sizeof(marker) - 1u));
    } else {
        assert(!strcmp(
            snag_json_string(json_object_get(result, "stdout"), "retained"), "buffered-output"));
    }
    snag_tools_collected(handle);
    json_decref(result);
    snag_config_free(&config);
}

static void
test_journal_failure_closes_owned_commands(void)
{
    struct snag_config config;
    struct snag_credential credential;
    struct snag_response_graph graph;
    char cwd[4096], handle[SNAG_ID_HEX_LEN + 1u], error[256] = {0};
    snag_config_init(&config);
    snag_credential_clear(&credential);
    assert(getcwd(cwd, sizeof(cwd)));
    for (unsigned int i = 0u; i < 2u; ++i) {
        uint32_t yield;
        json_t *result = NULL;
        make_call(&graph, "printf pending; sleep 5", cwd, 5000, NULL);
        struct snag_response_item call = snag_response_graph_item(&graph, 0u);
        assert(snag_tools_prepare(&call, &config, cwd, config.max_parallel_commands, handle, &yield,
                   &result) == 0);
        assert(
            snag_tools_start(&call, &config, &credential, cwd, &result, error, sizeof(error)) == 0);
        snag_response_graph_free(&graph);
    }
    fail_output = true;
    uint64_t deadline = snag_monotonic_ms() + 2000u;
    while (snag_tools_service(10, -1, error, sizeof(error)) == 0)
        assert(snag_monotonic_ms() < deadline);
    assert(errno == ENOSPC);
    assert(!strcmp(error, "fixture output journal unavailable"));
    snag_tools_shutdown();
    assert(!snag_tools_busy());
    fail_output = false;
    snag_config_free(&config);
}

static void
test_minimal_command_contract(void)
{
    const char *inputs[] = {"{\"command\":\"printf minimal-contract\"}",
        "{\"cmd\":\"printf minimal-contract\",\"yield_time_ms\":1000,\"max_output_bytes\":6000}",
        ("{\"max_output_bytes\":null,\"timeout_ms\":null,\"yield_ms\":null,\"stdin\":null,"
         "\"pty\":null,\"workdir\":null,\"command\":\"printf minimal-contract\"}")};
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
        json_t *args = json_loadb(inputs[i], strlen(inputs[i]), 0, NULL);
        json_t *result = run_tool_with_args("exec_command", args);
        assert(!strcmp(snag_json_string(result, "status"), "succeeded"));
        assert(strstr(snag_json_string(result, "model_text"), "minimal-contract"));
        json_decref(result);
    }
    /* Omitted stdin stays open. Handle-only polling sends no bytes or EOF. */
    json_t *started = run_tool_with_args("exec_command",
        json_pack("{s:s,s:i}", "command", "read line; printf '%s' \"$line\"", "yield_ms", 0));
    assert(!strcmp(snag_json_string(started, "status"), "running"));
    const char *handle = snag_json_string(started, "handle");
    json_t *result =
        run_tool_with_wait("write_stdin", json_pack("{s:s}", "handle", handle), NULL, NULL, 1u);
    assert(!strcmp(snag_json_string(result, "status"), "running"));
    json_decref(result);
    result = run_tool_with_args(
        "write_stdin", json_pack("{s:s,s:s}", "handle", handle, "data", "null\n"));
    assert(!strcmp(snag_json_string(result, "status"), "succeeded"));
    assert(strstr(snag_json_string(result, "model_text"), "null"));
    json_decref(result);
    json_decref(started);
}

static void
test_command_argument_feedback(void)
{
    char cwd[4096], handle[SNAG_ID_HEX_LEN + 1u];
    struct snag_config config;
    struct snag_response_graph graph;
    uint32_t yield_ms;
    assert(getcwd(cwd, sizeof(cwd)));
    snag_config_init(&config);
    config.max_timeout_ms = 2000u;
    config.max_wait_ms = 700000u;
    const char *fields[] = {
        "yield_time_ms", "cmd", "timeout_ms", "yield_ms", "max_output_bytes", "pty", "workdir"};
    const char *expected[] = {
        "yield_ms", "command", "2000", "700000", "max_output_bytes", "pty", "workdir"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        make_call(&graph, "printf never-run", cwd, 1000, NULL);
        struct snag_response_item call = snag_response_graph_item(&graph, 0u);
        json_t *value = i < 2    ? json_null()
                        : i == 2 ? json_integer(2001)
                        : i == 3 ? json_integer(700001)
                        : i == 4 ? json_integer(0)
                                 : json_string("invalid");
        assert(json_object_set_new(call.arguments, fields[i], value) == 0);
        /* Supplying canonical and legacy names together is ambiguous, even null. */
        json_t *result = NULL;
        assert(snag_tools_prepare(&call, &config, cwd, 4u, handle, &yield_ms, &result) == 1);
        assert(result && snag_tool_result_valid(result) == 0);
        assert(!strcmp(snag_json_string(result, "status"), "not_run"));
        assert(json_is_null(json_object_get(result, "handle")));
        const char *text = snag_json_string(result, "model_text");
        if (!strstr(text, expected[i]))
            fprintf(stderr, "missing argument diagnostic for %s: %s\n", fields[i], text);
        assert(strstr(text, expected[i]));
        json_decref(result);
        snag_response_graph_free(&graph);
    }
    snag_config_free(&config);
}

static void
test_many_secret_sources(void)
{
    struct snag_config config;
    struct snag_secret_set secrets = {0};
    char error[256] = {0};
    char value[64];

    snag_config_init(&config);
    for (unsigned int i = 0u; i < 140u; ++i) {
        (void)snprintf(value, sizeof(value), "\"many-secret-%u\"", i);
        assert(snag_config_add_secret(&config, value, NULL, error, sizeof(error)) == 0);
    }
    assert(config.secret_count == 140u);
    assert(snag_secret_set_build(&secrets, &config, NULL, error, sizeof(error)) == 0);
    assert(secrets.wire.count >= 140u);
    snag_secret_set_free(&secrets);
    snag_config_free(&config);
}

static void
test_secret_set_retained_limit(void)
{
    struct snag_credential credential;
    struct snag_secret_set exact = {0}, full = {0}, grown = {0};
    struct snag_secret_set ordinary = {0}, retained = {0};
    struct snag_secret_set source = {0}, expired = {0};
    struct snag_secret_set seed = {0}, unresolved = {0};
    struct snag_config retained_config = {0};
    char error[128] = {0};

    snag_credential_clear(&credential);
    memset(credential.value, 'x', 31u);
    credential.value[31] = '\0';
    credential.len = 31u;
    size_t exact_limit = 16u * sizeof(*exact.values) + 32u;
    assert(snag_secret_set_limit(&exact, exact_limit) == 0);
    assert(snag_secret_set_build(&exact, NULL, &credential, error, sizeof(error)) == 0);
    assert(exact.retained_bytes == exact_limit);
    assert(snag_secret_set_build(&exact, NULL, &credential, error, sizeof(error)) == 0);
    assert(exact.retained_bytes == exact_limit);
    credential.value[0] = 'y';
    assert(snag_secret_set_build(&exact, NULL, &credential, error, sizeof(error)) < 0);
    assert(exact.retained_bytes == exact_limit);
    snag_secret_set_free(&exact);

    size_t full_limit = 16u * sizeof(*full.values) + 16u * 4u;
    assert(snag_secret_set_limit(&full, full_limit) == 0);
    for (unsigned int i = 0u; i < 16u; ++i) {
        credential.len = 3u;
        assert(snprintf(credential.value, sizeof(credential.value), "f%02u", i) == 3);
        assert(snag_secret_set_build(&full, NULL, &credential, error, sizeof(error)) == 0);
    }
    assert(full.wire.count == full.capacity && full.retained_bytes == full_limit);
    size_t duplicate_bytes = full.retained_bytes;
    assert(snag_secret_set_build(&full, NULL, &credential, error, sizeof(error)) == 0);
    assert(full.wire.count == 16u && full.retained_bytes == duplicate_bytes);
    strcpy(credential.value, "new");
    assert(snag_secret_set_build(&full, NULL, &credential, error, sizeof(error)) < 0);
    assert(full.wire.count == 16u && full.retained_bytes == duplicate_bytes);
    snag_secret_set_free(&full);

    size_t grown_limit = 32u * sizeof(*grown.values) + 17u * 4u;
    assert(snag_secret_set_limit(&grown, grown_limit) == 0);
    for (unsigned int i = 0u; i < 17u; ++i) {
        credential.len = 3u;
        assert(snprintf(credential.value, sizeof(credential.value), "s%02u", i) == 3);
        assert(snag_secret_set_build(&grown, NULL, &credential, error, sizeof(error)) == 0);
    }
    assert(grown.capacity == 32u && grown.retained_bytes == grown_limit);
    strcpy(credential.value, "end");
    assert(snag_secret_set_build(&grown, NULL, &credential, error, sizeof(error)) < 0);
    snag_secret_set_free(&grown);

    assert(snag_secret_set_limit(&retained, SNAG_WIRE_BODY_MAX) == 0);
    for (unsigned int i = 0u; i < 129u; ++i) {
        int wrote = snprintf(credential.value, sizeof(credential.value), "%04u", i);
        assert(wrote == 4);
        memset(credential.value + wrote, 'z', SNAG_WIRE_SECRET_MAX - (size_t)wrote);
        credential.value[SNAG_WIRE_SECRET_MAX] = '\0';
        credential.len = SNAG_WIRE_SECRET_MAX;
        assert(snag_secret_set_build(&ordinary, NULL, &credential, error, sizeof(error)) == 0);
        size_t distinct_bytes = ordinary.retained_bytes;
        assert(snag_secret_set_build(&ordinary, NULL, &credential, error, sizeof(error)) == 0);
        assert(ordinary.retained_bytes == distinct_bytes);
        if (i < 127u)
            assert(snag_secret_set_build(&retained, NULL, &credential, error, sizeof(error)) == 0);
        else if (i == 127u)
            assert(snag_secret_set_build(&retained, NULL, &credential, error, sizeof(error)) < 0);
    }
    assert(ordinary.retained_bytes > SNAG_WIRE_BODY_MAX);
    snag_secret_set_free(&ordinary);
    snag_secret_set_free(&retained);

    strcpy(credential.value, "deadline-source");
    credential.len = strlen(credential.value);
    assert(snag_secret_set_build(&source, NULL, &credential, error, sizeof(error)) == 0);
    uint64_t deadline = snag_monotonic_ms();
    assert(snag_secret_set_build_until(
               &expired, NULL, &credential, deadline, error, sizeof(error)) < 0);
    assert(expired.wire.count == 0u);
    assert(snag_secret_set_merge_until(
               &expired, &source, deadline, error, sizeof(error)) < 0);
    assert(expired.wire.count == 0u);
    snag_secret_set_free(&source);
    snag_secret_set_free(&expired);

    assert(snag_config_add_secret(
               &retained_config, "\"retained-seed\"", NULL, error, sizeof(error)) == 0);
    snag_secret_source_snapshot(&retained_config.secrets[0]);
    strcpy(credential.value, "retained-seed");
    credential.len = strlen(credential.value);
    size_t seed_limit = 16u * sizeof(*seed.values) + credential.len + 1u;
    assert(snag_secret_set_limit(&seed, seed_limit) == 0);
    assert(snag_secret_set_build_retained_until(&seed, &retained_config, &credential, UINT64_MAX,
               error, sizeof(error)) == 0);
    assert(seed.wire.count == 1u && seed.retained_bytes == seed_limit && seed.checked_config &&
           !seed.unresolved_sources);
    assert(snag_config_add_secret(
               &retained_config, "\"unresolved-seed\"", NULL, error, sizeof(error)) == 0);
    assert(snag_secret_set_build_retained_until(
               &unresolved, &retained_config, NULL, UINT64_MAX, error, sizeof(error)) == 0);
    assert(unresolved.checked_config && unresolved.unresolved_sources);
    snag_secret_set_free(&seed);
    snag_secret_set_free(&unresolved);
    snag_config_free(&retained_config);
}

static void
test_pinned_output_lifetime(void)
{
    struct snag_config config;
    char error[256] = {0};
    char *shell = snag_default_shell();
    int reused[3];
    snag_config_init(&config);
    assert(shell && snag_config_add_secret(&config, "\"pinned-secret\"", NULL,
        error, sizeof(error)) == 0);
    for (unsigned int trial = 0u; trial < 3u; ++trial) {
        char id[33];
        (void)snprintf(id, sizeof(id), "%032x", trial + 1u);
        FILE *files[2] = {tmpfile(), tmpfile()};
        assert(files[0] && files[1]);
        int fds[2] = {dup(fileno(files[0])), dup(fileno(files[1]))};
        assert(fds[0] >= 0 && fds[1] >= 0);
        const char *command =
            trial == 2u ? "printf ready-abcdefghijklmnopqrstuvwxyz; exec sleep 30" :
            trial == 1u ? "printf 'retained\\303\\251\\303'; printf pinned-secret >&2; exit 7" :
                          "printf 'retained\\303\\251\\303'; printf pinned-secret >&2";
        assert(snag_tools_pinned_start(id, command, "/", shell, fds,
            &config, NULL, error, sizeof(error)) == 0);
        uint64_t deadline = snag_monotonic_ms() + 5000u;
        bool stopped = false;
        while (!snag_tools_ready(id) && snag_monotonic_ms() < deadline) {
            assert(snag_tools_service(10, SNAG_WAKE_INVALID, error, sizeof(error)) == 0);
            if (trial == 2u && !stopped) {
                struct stat st;
                assert(fstat(fileno(files[0]), &st) == 0);
                if (st.st_size >= 5) {
                    assert(snag_tools_signal(id) == 0);
                    stopped = true;
                }
            }
        }
        assert(snag_tools_ready(id));
        assert(trial != 2u || stopped);
        for (unsigned int s = 0u; s < 2u; ++s) {
            errno = 0;
            assert(fcntl(fds[s], F_GETFD) < 0 && errno == EBADF);
        }
        json_t *state = snag_tools_pinned_state(id);
        assert(state);
        if (trial < 2u) {
            assert(!strcmp(snag_json_string(state, "state"), trial ? "failed" : "exited"));
            assert(json_integer_value(json_object_get(state, "exit_code")) == (trial ? 7 : 0));
        } else {
            assert(!strcmp(snag_json_string(state, "state"), "signaled"));
        }
        json_decref(state);
        unsigned char bytes[128];
        rewind(files[0]);
        size_t length = fread(bytes, 1u, sizeof(bytes), files[0]);
        const char *expected = trial == 2u ? "ready-abcdefghijklmnopqrstuvwxyz" :
                                           "retained\303\251\303<redacted:secret>";
        assert(length == strlen(expected) && !memcmp(bytes, expected, length));
        rewind(files[1]);
        assert(fread(bytes, 1u, sizeof(bytes), files[1]) == 0u);
        assert(snag_tools_pinned_flush(id, error, sizeof(error)) == 0);
        fclose(files[0]);
        fclose(files[1]);
        reused[trial] = open("/dev/null", O_RDONLY);
        assert(reused[trial] >= 0);
    }
    /* Retained exit states must not close descriptors reused by another owner. */
    snag_tools_shutdown();
    for (unsigned int trial = 0u; trial < 3u; ++trial) {
        assert(fcntl(reused[trial], F_GETFD) >= 0);
        close(reused[trial]);
    }
    free(shell);
    snag_config_free(&config);
}

int
main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--converter-argv0-child")) {
        const char *name = strrchr(argv[0], '/');
        fputs(name ? name + 1 : argv[0], stdout);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--interrupt-child")) {
        assert(write(STDOUT_FILENO, "ready", 5u) == 5);
        for (;;) pause();
    }
    if (argc == 5 && !strcmp(argv[1], "--direct-argv-child")) {
        printf("%s|%s|%s", argv[2], argv[3], argv[4]);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--pinned-output-lifetime")) {
        test_pinned_output_lifetime();
        puts("test_tools pinned output lifetime: ok");
        return 0;
    }
    if (argc == 2 && snag_string_in(argv[1], "--output-recovery --output-partial")) {
        (void)signal(SIGPIPE, SIG_IGN);
        snag_tools_journal(retain_output, read_output, NULL);
        if (!strcmp(argv[1], "--output-recovery")) test_output_journal_recovery(0u);
        test_output_journal_recovery(1u);
        test_output_journal_recovery(2u);
        puts("test_tools output recovery: ok");
        return 0;
    }
#ifdef __APPLE__
    if (argc == 2 && !strcmp(argv[1], "--allocate-memory")) {
        assert(write(STDOUT_FILENO, "ready\n", 6u) == 6);
        size_t size = (size_t)2176u << 20;
        volatile unsigned char *memory = malloc(size);
        assert(memory);
        for (size_t i = 0; i < size; i += 4096u) memory[i] = (unsigned char)(i / 4096u);
        assert(snag_sleep_ms(3000u) == 0);
        free((void *)memory);
        return 0;
    }
#endif
    test_command_argument_feedback();
    test_atomic_sequence();
    test_child_wait_ownership();
    test_child_interrupt_mask(argv[0]);
    test_direct_argv(argv[0]);
#ifdef __APPLE__
    test_memory_before_exec();
    test_direct_memory(argv[0]);
#endif
    test_converter_boundary(argv[0]);
    (void)signal(SIGPIPE, SIG_IGN);
    snag_tools_journal(retain_output, read_output, NULL);
    test_output_journal_recovery(0u);
    test_output_journal_recovery(1u);
    test_output_journal_recovery(2u);
    test_minimal_command_contract();
    test_process_capacity_and_ready_collection();
    test_steering_with_blocked_stdin();
    test_journal_failure_closes_owned_commands();
    test_command_output_limit_selection();
    test_managed_output_ceiling();
    test_command_output_limit_is_optional_and_positive();
    test_approximate_output_limits();
    test_calibrated_output_limits();
    test_stdin_uses_blocking_child_fd();
    test_managed_process_hands_off_on_steering();
    test_wait_limit_and_pending_termination();
    test_managed_process_accepts_repeated_write_stdin();
    test_managed_process_close_returns_terminal_result();
    test_managed_close_kills_process_family();
    test_provider_secret_removed_from_environment();
    test_all_provider_secrets_removed_and_redacted();
    test_secret_snapshot_rotation();
    test_many_secret_sources();
    test_secret_set_retained_limit();
    test_pinned_output_lifetime();
    test_apply_patch_rejects_null_result();
    test_provider_secret_redacted("printf secret-value-for-test");
    test_provider_secret_redacted("printf '%8190ssecret-value-for-test' ''");
    puts("test_tools: ok");
    snag_tools_shutdown();
    for (size_t i = 0u; i < output_count; ++i)
        for (unsigned int s = 0u; s < 2u; ++s) snag_buf_free(&output_journal[i].streams[s]);
    return 0;
}
