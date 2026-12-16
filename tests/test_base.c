/* SPDX-License-Identifier: GPL-2.0-only */
#include "base.h"
#include "base64.h"
#include "pcm.h"
#include "fs.h"
#include "wake.h"
#include "net.h"
#include "term_host.h"
#include "session_host.h"
#include "session_relay.h"
#include "session_client.h"
#include "process_host.h"
#include "office.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef SNAJPAGENT_STATIC_UTF8
#include <wchar.h>
#endif
#ifdef SNAJPAGENT_STATIC_UTF8
#include <unistr.h>
#endif
#include <locale.h>
#include <regex.h>
#include <signal.h>
#include <stdatomic.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <tlhelp32.h>
#include <wspiapi.h>
#undef getaddrinfo
#undef freeaddrinfo
#undef getnameinfo
#else
#include <fcntl.h>
#if defined(__linux__)
#include <pty.h>
#elif defined(__FreeBSD__)
#include <libutil.h>
#else
#include <util.h>
#endif
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>
#endif

static void
test_file_change_precision(void)
{
    snag_file_info before = {0};
    snag_file_info after = {0};
    assert(snag_file_unchanged(&before, &after));
#ifdef _WIN32
    after.mtime_nsec = 1u;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    after.st_mtimespec.tv_nsec = 1;
#else
    after.st_mtim.tv_nsec = 1;
#endif
    assert(!snag_file_unchanged(&before, &after));
    before = after;
    assert(snag_file_unchanged(&before, &after));
#ifndef _WIN32
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    after.st_ctimespec.tv_nsec = 1;
#else
    after.st_ctim.tv_nsec = 1;
#endif
    assert(!snag_file_unchanged(&before, &after));
#endif
}

static void
test_term_modes_pending_output(void)
{
#ifndef _WIN32
    /* The session owner waits for the UI while its relay is not reading the
     * private PTY. Input mode changes must leave queued output for that relay. */
    for (unsigned int operation = 0u; operation < 3u; ++operation) {
        int master, slave;
        assert(openpty(&master, &slave, NULL, NULL, NULL) == 0);
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            close(master);
            assert(dup2(slave, STDIN_FILENO) == STDIN_FILENO);
            struct snag_term_host host = {0};
            assert(snag_term_input_capture(&host) == 0);
            if (!operation) assert(snag_term_input_raw(&host, true) == 0);
            assert(write(slave, "retained-output", 15u) == 15);
            if (!operation)
                assert(snag_term_input_restore(&host, true) == 0);
            else if (operation == 1u)
                assert(snag_term_input_raw(&host, true) == 0);
            else
                assert(snag_term_input_hidden(&host) == 0);
            assert(snag_term_input_restore(&host, false) == 0);
            struct termios restored = {0};
            assert(tcgetattr(slave, &restored) == 0);
            assert(restored.c_iflag == host.input_mode.c_iflag);
            assert(restored.c_oflag == host.input_mode.c_oflag);
            tcflag_t changed = restored.c_lflag ^ host.input_mode.c_lflag;
#ifdef PENDIN
            /* BSD marks input for reprocessing when canonical mode returns. */
            changed &= (tcflag_t)~PENDIN;
#endif
            assert(!changed);
            assert(restored.c_cflag == host.input_mode.c_cflag);
            assert(!memcmp(restored.c_cc, host.input_mode.c_cc, sizeof(restored.c_cc)));
            _exit(0);
        }
        int status;
        pid_t ended = 0;
        uint64_t deadline = snag_monotonic_ms() + 2000u;
        while (!ended && snag_monotonic_ms() < deadline) {
            ended = waitpid(child, &status, WNOHANG);
            assert(ended >= 0);
            struct timespec delay = {0, 1000000};
            if (!ended) nanosleep(&delay, NULL);
        }
        if (!ended) {
            assert(kill(child, SIGKILL) == 0);
            assert(waitpid(child, &status, 0) == child);
            fprintf(stderr, "terminal mode operation %u waited for queued output\n", operation);
        }
        assert(ended == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        char output[32];
        int flags = fcntl(master, F_GETFL);
        assert(flags >= 0 && fcntl(master, F_SETFL, flags | O_NONBLOCK) == 0);
        assert(read(master, output, sizeof(output)) == 15);
        assert(!memcmp(output, "retained-output", 15u));
        close(master);
        close(slave);
    }
#endif
}

static FILE *
test_tmpfile(void)
{
#ifdef _WIN32
    return tmpfile();
#else
    /* Android's libc tmpfile ignores the app-private TMPDIR. */
    const char *temp = getenv("TMPDIR");
    char path[4096];
    assert(snprintf(path, sizeof(path), "%s/snajpagent-file-XXXXXX",
               temp && temp[0] ? temp : "/tmp") < (int)sizeof(path));
    int fd = mkstemp(path);
    assert(fd >= 0 && unlink(path) == 0);
    FILE *file = fdopen(fd, "w+");
    assert(file);
    return file;
#endif
}

static atomic_int shutdown_signal_seen;
#if (!defined(__APPLE__) || __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 1070) &&              \
    (!defined(__FreeBSD__) || __FreeBSD__ >= 6)
static _Thread_local int thread_local_value = 7;
#endif
static int thread_parent_owner, thread_child_owner;

#ifdef _WIN32
static unsigned __stdcall
#else
static void *
#endif
thread_local_worker(void *unused)
{
    _Alignas(16) volatile unsigned char aligned[16] = {0};
    volatile uintptr_t address = (uintptr_t)aligned;
    assert(address % 16u == 0u && aligned[0] == 0u);
    (void)unused;
#if (!defined(__APPLE__) || __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 1070) &&              \
    (!defined(__FreeBSD__) || __FreeBSD__ >= 6)
    assert(thread_local_value == 7);
    thread_local_value = 13;
#endif
    assert(snag_term_output_owner() == NULL);
    snag_term_output_bind((struct snag_term *)&thread_child_owner);
    assert(snag_term_output_owner() == (struct snag_term *)&thread_child_owner);
    snag_term_output_bind(NULL);
    assert(snag_term_output_owner() == NULL);
    return 0;
}

static void
test_memory_primitives(void)
{
    _Alignas(16) unsigned char bytes[128], expected[128];
    void *(*volatile copy)(void *, const void *, size_t) = memcpy;
    void *(*volatile move)(void *, const void *, size_t) = memmove;
    void *(*volatile fill)(void *, int, size_t) = memset;
    for (size_t size = 0u; size <= 32u; ++size) {
        for (size_t offset = 0u; offset < 8u; ++offset) {
            for (size_t i = 0u; i < sizeof(bytes); ++i) bytes[i] = expected[i] = (unsigned char)i;
            assert(copy(bytes + offset, bytes + 64u, size) == bytes + offset);
            for (size_t i = 0u; i < size; ++i) expected[offset + i] = (unsigned char)(64u + i);
            assert(!memcmp(bytes, expected, sizeof(bytes)));
            assert(move(bytes + 64u, bytes + 64u + offset, size) == bytes + 64u);
            for (size_t i = 0u; i < size; ++i)
                expected[64u + i] = (unsigned char)(64u + offset + i);
            assert(!memcmp(bytes, expected, sizeof(bytes)));
            for (size_t i = 0u; i < sizeof(bytes); ++i) bytes[i] = expected[i] = (unsigned char)i;
            assert(move(bytes + 64u + offset, bytes + 64u, size) == bytes + 64u + offset);
            for (size_t i = 0u; i < size; ++i)
                expected[64u + offset + i] = (unsigned char)(64u + i);
            assert(!memcmp(bytes, expected, sizeof(bytes)));
            assert(fill(bytes + offset, 0xa5, size) == bytes + offset);
            for (size_t i = 0u; i < size; ++i) expected[offset + i] = 0xa5;
            assert(!memcmp(bytes, expected, sizeof(bytes)));
        }
    }
}

static void
test_thread_local(void)
{
#if (!defined(__APPLE__) || __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 1070) &&              \
    (!defined(__FreeBSD__) || __FreeBSD__ >= 6)
    thread_local_value = 41;
#endif
    assert(snag_term_output_owner() == NULL);
    snag_term_output_bind((struct snag_term *)&thread_parent_owner);
    for (int i = 0; i < 2; ++i) {
#ifdef _WIN32
        HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, thread_local_worker, NULL, 0, NULL);
        DWORD status;
        assert(thread && WaitForSingleObject(thread, 5000u) == WAIT_OBJECT_0);
        assert(GetExitCodeThread(thread, &status) && status == 0 && CloseHandle(thread));
#else
        pthread_t thread;
        void *result;
        assert(pthread_create(&thread, NULL, thread_local_worker, NULL) == 0);
        assert(pthread_join(thread, &result) == 0 && result == NULL);
#endif
#if (!defined(__APPLE__) || __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 1070) &&              \
    (!defined(__FreeBSD__) || __FreeBSD__ >= 6)
        assert(thread_local_value == 41);
#endif
        assert(snag_term_output_owner() == (struct snag_term *)&thread_parent_owner);
    }
    snag_term_output_bind(NULL);
    assert(snag_term_output_owner() == NULL);
}

static void
test_shutdown_signal(int number)
{
    atomic_store(&shutdown_signal_seen, number);
}

#ifdef _WIN32
static BOOL
test_create_symbolic_link(const char *link, const char *target, DWORD flags)
{
    BOOLEAN(WINAPI * create)(LPCSTR, LPCSTR, DWORD);
    FARPROC function = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateSymbolicLinkA");
    memcpy(&create, &function, sizeof(create));
    if (!create) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return FALSE;
    }
    return create(link, target, flags);
}

static void
test_cmd_argument_probe(void)
{
    WCHAR program[32768], copy[MAX_PATH], temp[MAX_PATH];
    assert(GetModuleFileNameW(NULL, program, 32768u));
    char id[SNAG_ID_HEX_LEN + 1u];
    assert(snag_random_id(id) == 0 && GetTempPathW(MAX_PATH, temp));
    assert(swprintf(copy, MAX_PATH, L"%lsquote-%hs %%PATH%% & \x4e2d.exe", temp, id) > 0);
    assert(CopyFileW(program, copy, TRUE));
    assert(SetFileAttributesW(copy, FILE_ATTRIBUTE_NORMAL));
    char *shell = snag_default_shell();
    wchar_t *exe = snag_utf8_to_wide(shell);
    char *program_utf8 = snag_wide_to_utf8(copy);
    assert(exe && program_utf8);
    assert(SetEnvironmentVariableW(L"PATH^", L"unexpected-expansion"));
    const char *cases[] = {"", "plain", "a%PATH% & b!x!^<c>", "spaces and (parens)",
        "embedded \" quote", "C:\\tail\\", "quote\\\"after", "\xe4\xb8\xad \xf0\x9f\x98\x80",
        "literal %snpct% !snbang!"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char marked[512];
        assert(snprintf(marked, sizeof(marked), "x%s", cases[i]) > 0);
        wchar_t *expected = snag_utf8_to_wide(marked);
        assert(expected && SetEnvironmentVariableW(L"SNAJPAGENT_QUOTE_EXPECT", expected));
        free(expected);
        struct snag_buf inner, outer;
        snag_buf_init(&inner, 32768u);
        snag_buf_init(&outer, 32768u);
        assert(snag_command_argument(&inner, program_utf8) == 0);
        assert(snag_buf_append(&inner, " --quote-probe", 14u) == 0);
        assert(snag_command_argument(&inner, cases[i]) == 0 && snag_command_finish(&inner) == 0 &&
               snag_buf_terminate(&inner) == 0);
        assert(snag_buf_printf(&outer, "\"%s\" /d /v:off /s /c \"%s\"", shell, inner.data) == 0);
        assert(snag_buf_terminate(&outer) == 0);
        wchar_t *command = snag_utf8_to_wide((char *)outer.data);
        STARTUPINFOW startup = {.cb = sizeof(startup)};
        PROCESS_INFORMATION child;
        assert(command &&
               CreateProcessW(exe, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &child));
        assert(CloseHandle(child.hThread));
        assert(WaitForSingleObject(child.hProcess, 5000u) == WAIT_OBJECT_0);
        DWORD code;
        assert(GetExitCodeProcess(child.hProcess, &code) && CloseHandle(child.hProcess));
        if (code) {
            (void)fprintf(stderr, "cmd quote case=%zu status=%lu command=%s\n", i,
                (unsigned long)code, outer.data);
            abort();
        }
        free(command);
        snag_buf_free(&inner);
        snag_buf_free(&outer);
    }
    assert(SetEnvironmentVariableW(L"SNAJPAGENT_QUOTE_EXPECT", NULL));
    assert(SetEnvironmentVariableW(L"PATH^", NULL));
    free(program_utf8);
    assert(DeleteFileW(copy));
    free(shell);
    free(exe);
}

static void
test_child_pipe_privacy(void)
{
    HANDLE token;
    DWORD size = 0;
    assert(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    assert(!GetTokenInformation(token, TokenUser, NULL, 0, &size) && size);
    TOKEN_USER *user = malloc(size);
    assert(user && GetTokenInformation(token, TokenUser, user, size, &size));
    assert(CloseHandle(token));
    const DWORD streams[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (size_t i = 0; i < 3u; ++i) {
        PSECURITY_DESCRIPTOR descriptor = NULL;
        PACL acl = NULL;
        PSID owner = NULL;
        assert(GetSecurityInfo(GetStdHandle(streams[i]), SE_FILE_OBJECT,
                   OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL, &acl, NULL,
                   &descriptor) == ERROR_SUCCESS);
        assert(owner && EqualSid(owner, user->User.Sid) && acl && acl->AceCount == 1u);
        SECURITY_DESCRIPTOR_CONTROL control;
        DWORD revision;
        assert(GetSecurityDescriptorControl(descriptor, &control, &revision) &&
               (control & SE_DACL_PROTECTED));
        ACCESS_ALLOWED_ACE *allow;
        assert(GetAce(acl, 0, (void **)&allow));
        assert(allow->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && !allow->Header.AceFlags &&
               allow->Mask == FILE_ALL_ACCESS && EqualSid(&allow->SidStart, owner));
        LocalFree(descriptor);
    }
    free(user);
}

static int
native_process_child(const char *mode)
{
    unsigned char bytes[4096];
    DWORD got, written;
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE), output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!strcmp(mode, "echo")) test_child_pipe_privacy();
    char *probe = snag_environment("SNAJPAGENT_INHERIT_PROBE");
    if (probe) {
        (void)SetEvent((HANDLE)(uintptr_t)strtoull(probe, NULL, 10));
        free(probe);
    }
    if (!strcmp(mode, "shared-standard") || !strcmp(mode, "shared-error")) {
        if (!strcmp(mode, "shared-error")) output = GetStdHandle(STD_ERROR_HANDLE);
        return WriteConsoleW(output, L"shared", 6u, &written, NULL) && written == 6u ? 0 : 1;
    }
    if (!strcmp(mode, "tree")) {
        WCHAR program[32768], command[32768];
        assert(GetModuleFileNameW(NULL, program, 32768u));
        assert(swprintf(command, 32768u, L"\"%ls\" -c wait", program) > 0);
        STARTUPINFOW startup = {.cb = sizeof(startup),
            .dwFlags = STARTF_USESTDHANDLES,
            .hStdInput = input,
            .hStdOutput = output,
            .hStdError = GetStdHandle(STD_ERROR_HANDLE)};
        PROCESS_INFORMATION child;
        assert(CreateProcessW(program, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &child));
        char message[64];
        int n = snprintf(
            message, sizeof(message), "descendant=%lu\n", (unsigned long)child.dwProcessId);
        assert(
            n > 0 && WriteFile(output, message, (DWORD)n, &written, NULL) && written == (DWORD)n);
        assert(CloseHandle(child.hThread) && CloseHandle(child.hProcess));
        return 0;
    }
    if (!strcmp(mode, "interrupt-ready"))
        assert(WriteFile(output, "interrupt-ready\r\n", 17u, &written, NULL) && written == 17u);
    if (!strcmp(mode, "wait") || !strcmp(mode, "interrupt-ready")) {
        Sleep(30000u);
        return 0;
    }
    if (!strcmp(mode, "flood")) {
        memset(bytes, 'x', sizeof(bytes));
        for (size_t i = 63u; i < sizeof(bytes); i += 64u) bytes[i] = '\n';
        for (;;)
            assert(WriteFile(output, bytes, sizeof(bytes), &written, NULL) &&
                   written == sizeof(bytes));
    }
    if (!strcmp(mode, "unicode")) {
        wchar_t text[32];
        const wchar_t expected[] = {L'A', 0x4e2d, 0xd83d, 0xde00, L'Z', L'\r', L'\n'};
        assert(ReadConsoleW(input, text, 32u, &got, NULL));
        assert(got == sizeof(expected) / sizeof(expected[0]) &&
               !memcmp(text, expected, sizeof(expected)));
        assert(WriteFile(output, "unicode-ok\r\n", 12u, &written, NULL) && written == 12u);
        for (;;) {
            INPUT_RECORD event;
            assert(ReadConsoleInputW(input, &event, 1u, &got) && got == 1u);
            if (event.EventType != WINDOW_BUFFER_SIZE_EVENT) continue;
            CONSOLE_SCREEN_BUFFER_INFO info;
            assert(GetConsoleScreenBufferInfo(output, &info));
            if (info.srWindow.Right - info.srWindow.Left == 79 &&
                info.srWindow.Bottom - info.srWindow.Top == 22)
                break;
        }
        assert(WriteFile(output, "resize-ok\r\n", 11u, &written, NULL) && written == 11u);
        return 0;
    }
    do {
        if (!ReadFile(input, bytes, sizeof(bytes), &got, NULL)) {
            assert(GetLastError() == ERROR_BROKEN_PIPE);
            break;
        }
        if (!got) break;
        assert(WriteFile(output, bytes, got, &written, NULL) && written == got);
    } while (strcmp(mode, "line"));
    return 0;
}

static void
test_standard_console_creation(void)
{
    wchar_t program[32768], command[32768];
    assert(GetModuleFileNameW(NULL, program, 32768u));
    SECURITY_ATTRIBUTES event_security = {sizeof(event_security), NULL, TRUE};
    HANDLE excluded = CreateEventW(&event_security, TRUE, FALSE, NULL);
    wchar_t probe[32];
    assert(excluded && swprintf(probe, 32u, L"%llu", (unsigned long long)(uintptr_t)excluded) > 0);
    assert(SetEnvironmentVariableW(L"SNAJPAGENT_INHERIT_PROBE", probe));
    for (unsigned int variant = 0; variant < 4u; ++variant) {
        unsigned int slot = variant / 2u;
        DWORD which = slot ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE;
        assert(swprintf(command, 32768u, L"\"%ls\" -c shared-%ls", program,
                   slot ? L"error" : L"standard") > 0);
        SECURITY_ATTRIBUTES security = {sizeof(security), NULL, variant % 2u != 0};
        HANDLE screen = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &security, CONSOLE_TEXTMODE_BUFFER, NULL);
        assert(screen != INVALID_HANDLE_VALUE && SetConsoleCursorPosition(screen, (COORD){0, 0}));
        HANDLE original = GetStdHandle(which);
        assert(SetStdHandle(which, screen));
        STARTUPINFOW startup = {.cb = sizeof(startup)};
        PROCESS_INFORMATION child;
        BOOL created = CreateProcessW(program, command, NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP,
            NULL, NULL, &startup, &child);
        assert(SetStdHandle(which, original) && created);
        assert(CloseHandle(child.hThread) &&
               WaitForSingleObject(child.hProcess, 5000u) == WAIT_OBJECT_0);
        DWORD status, got;
        assert(GetExitCodeProcess(child.hProcess, &status) && CloseHandle(child.hProcess));
        wchar_t text[6] = {0};
        assert(ReadConsoleOutputCharacterW(screen, text, 6u, (COORD){0, 0}, &got));
        assert(got == 6u);
        if (variant % 2u || !status)
            assert(status == 0 && !wmemcmp(text, L"shared", 6u));
        else
            assert(status == 1 && text[0] == L' ');
        struct snag_output_broker *broker = NULL;
        assert(SetStdHandle(which, screen));
        int rc = snag_output_broker_write_standard(&broker, slot, "slot", 4u, NULL, NULL);
        int error = errno;
        assert(SetStdHandle(which, original));
        if (variant % 2u) {
            assert(rc == 0);
            assert(ReadConsoleOutputCharacterW(screen, text, 4u, (COORD){6, 0}, &got));
            assert(got == 4u && !wmemcmp(text, L"slot", 4u));
        } else
            assert(rc == -1 && error == ENOTSUP && !broker);
        snag_output_broker_close(broker);
        assert(CloseHandle(screen));
    }
    assert(WaitForSingleObject(excluded, 0) == WAIT_TIMEOUT && CloseHandle(excluded));
    assert(SetEnvironmentVariableW(L"SNAJPAGENT_INHERIT_PROBE", NULL));
}

static void
test_native_process_input(bool pty, bool isolated)
{
    SECURITY_ATTRIBUTES security = {sizeof(security), NULL, TRUE};
    HANDLE excluded = CreateEventW(&security, TRUE, FALSE, NULL);
    wchar_t probe[32];
    assert(excluded && swprintf(probe, 32u, L"%llu", (unsigned long long)(uintptr_t)excluded) > 0);
    assert(SetEnvironmentVariableW(L"SNAJPAGENT_INHERIT_PROBE", probe));
    WCHAR program[32768];
    assert(GetModuleFileNameW(NULL, program, 32768u));
    char *executable = snag_wide_to_utf8(program), *directory = snag_realpath(".");
    char **env = snag_environment_entries();
    struct snag_child child;
    snag_child_init(&child);
    assert(executable && directory && env);
    if (isolated) {
        assert(snag_child_spawn_isolated(
                   &child, "C:/no-such-snajpagent.exe", "echo", directory, env) < 0);
        assert(errno == ENOENT && !child.native);
    }
#ifdef SNAG_LEGACY_PTY
    if (pty && isolated)
        assert(snag_child_spawn_legacy_pty(&child, executable, "unicode", directory, env) == 0);
    else
#endif
        assert((isolated ? snag_child_spawn_isolated(&child, executable, "echo", directory, env)
                         : snag_child_spawn(&child, executable, pty ? "line" : "echo", directory,
                               env, pty)) == 0);
    unsigned char payload[131072];
    size_t size = pty ? (isolated ? 10u : 13u) : sizeof(payload), written = 0;
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (unsigned char)(i % 251u);
    if (pty)
        memcpy(payload, isolated ? "A\xe4\xb8\xad\xf0\x9f\x98\x80Z\r" : "native stdin\r", size);
    struct snag_buf output;
    snag_buf_init(&output, 2u * sizeof(payload));
    bool input_open = true, open[2] = {true, !pty};
    bool resized = false;
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (open[0] || open[1] || snag_child_exited(&child) == 0) {
        assert(snag_monotonic_ms() < deadline);
        struct snag_child_event events[3];
        size_t count = 0;
        for (unsigned int i = 0; i < 2u; ++i)
            if (open[i]) events[count++] = (struct snag_child_event){&child, i, SNAG_CHILD_READ, 0};
        if (input_open)
            events[count++] = (struct snag_child_event){&child, 2u, SNAG_CHILD_WRITE, 0};
        assert(snag_child_wait(events, count, SNAG_WAKE_INVALID, 20) >= 0);
        for (size_t i = 0; i < count; ++i) {
            unsigned int stream = events[i].stream;
            if (!events[i].revents) continue;
            if (stream == 2u) {
                ssize_t n = snag_child_write(&child, payload + written, size - written);
                if (n < 0) {
                    assert(errno == EAGAIN);
                    continue;
                }
                assert(n > 0 && (size_t)n <= size - written);
                written += (size_t)n;
                if (written == size) {
                    input_open = false;
                    snag_child_close_stream(&child, 2u);
                }
            } else {
                unsigned char bytes[4096];
                ssize_t n = snag_child_read(&child, stream, bytes, sizeof(bytes));
                assert(n >= 0);
                if (!n) {
                    open[stream] = false;
                    snag_child_close_stream(&child, stream);
                } else if (!stream) {
                    assert(snag_buf_append(&output, bytes, (size_t)n) == 0);
                    if (pty && isolated && !resized) {
                        assert(snag_buf_terminate(&output) == 0);
                        if (strstr((char *)output.data, "unicode-ok")) {
                            HANDLE original = GetStdHandle(STD_ERROR_HANDLE);
                            HANDLE screen = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CONSOLE_TEXTMODE_BUFFER,
                                NULL);
                            SMALL_RECT size = {0, 0, 79, 22};
                            assert(screen != INVALID_HANDLE_VALUE &&
                                   SetConsoleWindowInfo(screen, TRUE, &size));
                            assert(SetStdHandle(STD_ERROR_HANDLE, screen));
                            snag_child_resize(&child);
                            assert(SetStdHandle(STD_ERROR_HANDLE, original) && CloseHandle(screen));
                            resized = true;
                        }
                    }
                }
            }
        }
    }
    assert(written == size && snag_child_reap(&child) == 0 && child.exit_code == 0);
    if (pty) {
        assert(snag_buf_terminate(&output) == 0);
        assert(strstr((char *)output.data, isolated ? "unicode-ok" : "native stdin"));
        if (isolated) assert(resized && strstr((char *)output.data, "resize-ok"));
    } else
        assert(output.len == size && !memcmp(output.data, payload, size));
    snag_child_free(&child);
    assert(WaitForSingleObject(excluded, 0) == WAIT_TIMEOUT && CloseHandle(excluded));
    assert(SetEnvironmentVariableW(L"SNAJPAGENT_INHERIT_PROBE", NULL));
    snag_buf_free(&output);
    snag_environment_entries_free(env);
    free(executable);
    free(directory);
}

static void
test_direct_argv_limits(void)
{
    char *program = snag_program_path(NULL), *dir = snag_realpath(".");
    char id[SNAG_ID_HEX_LEN + 1u];
    assert(dir && snag_random_id(id) == 0);
    char *scratch = snag_path_join(dir, id);
    assert(scratch && snag_mkdir_private(scratch) == 0);
    char **env = snag_environment_entries();
    const char *args[] = {program, "--direct-argv-limits", scratch, NULL};
    struct snag_child child;
    snag_child_init(&child);
    assert(program && dir && env && snag_child_spawn_argv(&child, args, scratch, env) == 0);
    snag_child_close_stream(&child, 2u);
    DWORD started = GetTickCount();
    while (!snag_child_exited(&child) && GetTickCount() - started < 10000u) Sleep(10u);
    assert(snag_child_exited(&child));
    assert(snag_child_reap(&child) == 0 && child.exit_code == 0);
    snag_child_free(&child);
    free(program);
    free(dir);
    snag_environment_entries_free(env);
    assert(snag_unlink_at(-1, scratch, true) == 0);
    free(scratch);
}

static void
test_native_process(bool pty, bool legacy)
{
    char *shell = snag_default_shell();
    char *canonical_shell = shell ? snag_realpath(shell) : NULL;
    free(shell);
    shell = canonical_shell;
    char **env = snag_environment_entries();
    char *directory = snag_realpath(".");
    struct snag_child child;
    snag_child_init(&child);
    assert(shell && env && directory);
#ifdef SNAG_LEGACY_PTY
    if (legacy) {
        int rc = snag_child_spawn_legacy_pty(
            &child, shell, "echo native-out&echo native-err 1>&2&exit /b 7", directory, env);
        if (rc < 0)
            (void)fprintf(
                stderr, "legacy spawn errno=%d winerr=%lu\n", errno, (unsigned long)GetLastError());
        assert(rc == 0);
    } else
#else
    (void)legacy;
#endif
        assert(snag_child_spawn(&child, shell, "echo native-out&echo native-err 1>&2&exit /b 7",
                   directory, env, pty) == 0);
    snag_child_close_stream(&child, 2u);
    bool open[2] = {true, !pty};
    struct snag_buf output[2];
    snag_buf_init(&output[0], 4096u);
    snag_buf_init(&output[1], 4096u);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (open[0] || open[1] || snag_child_exited(&child) == 0) {
        if (snag_monotonic_ms() >= deadline) {
            (void)fprintf(stderr,
                "native process timeout pty=%d exited=%d open=%d/%d bytes=%zu/%zu\n", pty,
                snag_child_exited(&child), open[0], open[1], output[0].len, output[1].len);
            abort();
        }
        struct snag_child_event events[2];
        size_t count = 0;
        for (unsigned int i = 0; i < 2u; ++i)
            if (open[i]) events[count++] = (struct snag_child_event){&child, i, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(events, count, SNAG_WAKE_INVALID, 20) >= 0);
        for (size_t i = 0; i < count; ++i)
            if (events[i].revents) {
                char bytes[4096];
                unsigned int stream = events[i].stream;
                ssize_t n = snag_child_read(&child, stream, bytes, sizeof(bytes));
                assert(n >= 0);
                if (!n) {
                    open[stream] = false;
                    snag_child_close_stream(&child, stream);
                } else
                    assert(snag_buf_append(&output[stream], bytes, (size_t)n) == 0);
            }
    }
    assert(snag_child_reap(&child) == 0 && child.exit_code == 7);
    for (size_t i = 0; i < 2u; ++i) assert(snag_buf_terminate(&output[i]) == 0);
    if (!strstr((char *)output[0].data, "native-out") ||
        !strstr((char *)output[pty ? 0u : 1u].data, "native-err")) {
        (void)fprintf(stderr, "native output pty=%u legacy=%u bytes=%zu/%zu\n", (unsigned int)pty,
            (unsigned int)legacy, output[0].len, output[1].len);
        for (size_t i = 0; i < output[0].len && i < 512u; ++i)
            (void)fprintf(stderr, "%02x ", output[0].data[i]);
        (void)fprintf(stderr, "\n");
        abort();
    }
    snag_child_free(&child);
    snag_buf_free(&output[0]);
    snag_buf_free(&output[1]);
    free(shell);
    free(directory);
    snag_environment_entries_free(env);
}

struct native_wait_wake {
    snag_wake_fd wake;
    HANDLE ready, go;
    uint64_t delay, sent_at;
};

static unsigned int __stdcall
wake_native_process_wait(void *opaque)
{
    struct native_wait_wake *wake = opaque;
    assert(SetEvent(wake->ready));
    assert(WaitForSingleObject(wake->go, 5000u) == WAIT_OBJECT_0);
    uint64_t start = snag_monotonic_ms();
    assert(snag_sleep_ms(40u) == 0);
    wake->delay = snag_monotonic_ms() - start;
    wake->sent_at = snag_monotonic_ms();
    snag_wakeup_send(wake->wake);
    return 0;
}

static void
test_native_process_fanout(void)
{
    WCHAR program[32768];
    assert(GetModuleFileNameW(NULL, program, 32768u));
    char *executable = snag_wide_to_utf8(program), *directory = snag_realpath(".");
    char **env = snag_environment_entries();
    struct snag_child children[32];
    struct snag_child_event events[96];
    unsigned char bytes[4096] = {0};
    assert(executable && directory && env);
    for (size_t i = 0; i < 32u; ++i) {
        snag_child_init(&children[i]);
        assert(snag_child_spawn(&children[i], executable, "wait", directory, env, false) == 0);
        size_t sent = 0;
        for (;;) {
            ssize_t n = snag_child_write(&children[i], bytes, sizeof(bytes));
            if (n < 0) {
                assert(errno == EAGAIN);
                break;
            }
            assert(n > 0);
            sent += (size_t)n;
            assert(sent <= 256u * 1024u);
        }
        for (unsigned int stream = 0; stream < 3u; ++stream)
            events[i * 3u + stream] = (struct snag_child_event){
                &children[i], stream, stream == 2u ? SNAG_CHILD_WRITE : SNAG_CHILD_READ, 0};
    }
    snag_wake_fd wake[2];
    assert(snag_wakeup_create(wake) == 0);
    struct native_wait_wake sender = {.wake = wake[1],
        .ready = CreateEventW(NULL, TRUE, FALSE, NULL),
        .go = CreateEventW(NULL, TRUE, FALSE, NULL)};
    assert(sender.ready && sender.go);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, wake_native_process_wait, &sender, 0, NULL);
    assert(thread && WaitForSingleObject(sender.ready, 5000u) == WAIT_OBJECT_0);
    uint64_t start = snag_monotonic_ms();
    assert(SetEvent(sender.go));
    assert(snag_child_wait(events, 96u, wake[0], 1000) > 0);
    uint64_t returned_at = snag_monotonic_ms();
    uint64_t elapsed = returned_at - start;
    assert(WaitForSingleObject(thread, 1000u) == WAIT_OBJECT_0 && CloseHandle(thread));
    assert(returned_at >= sender.sent_at);
    uint64_t delivery = returned_at - sender.sent_at;
    if (delivery >= 500u)
        (void)fprintf(stderr, "fanout wake: wait=%llu ms sender=%llu ms delivery=%llu ms\n",
            (unsigned long long)elapsed, (unsigned long long)sender.delay,
            (unsigned long long)delivery);
    assert(delivery < 500u);
    for (size_t i = 0; i < 96u; ++i) assert(!events[i].revents);
    assert(CloseHandle(sender.ready) && CloseHandle(sender.go));
    snag_wakeup_drain(wake[0]);
    snag_wakeup_close(wake);
    for (size_t i = 0; i < 32u; ++i) snag_child_signal(&children[i], SNAG_CHILD_KILL);
    for (size_t i = 0; i < 32u; ++i) snag_child_free(&children[i]);
    snag_environment_entries_free(env);
    free(executable);
    free(directory);
}

static void
test_native_process_descendant(bool isolated, bool legacy)
{
    WCHAR program[32768];
    assert(GetModuleFileNameW(NULL, program, 32768u));
    char *executable = snag_wide_to_utf8(program), *directory = snag_realpath(".");
    char **env = snag_environment_entries();
    struct snag_child child;
    snag_child_init(&child);
    assert(executable && directory && env);
#ifdef SNAG_LEGACY_PTY
    if (legacy)
        assert(snag_child_spawn_legacy_pty(&child, executable, "tree", directory, env) == 0);
    else
#endif
        assert(
            (isolated ? snag_child_spawn_isolated(&child, executable, "tree", directory, env)
                      : snag_child_spawn(&child, executable, "tree", directory, env, false)) == 0);
    snag_child_close_stream(&child, 2u);
    char message[512] = {0};
    size_t used = 0;
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (!strchr(message, '\n')) {
        assert(snag_monotonic_ms() < deadline);
        struct snag_child_event event = {&child, 0u, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(&event, 1u, SNAG_WAKE_INVALID, 20) >= 0);
        if (event.revents) {
            ssize_t n = snag_child_read(&child, 0u, message + used, sizeof(message) - used - 1u);
            assert(n > 0);
            used += (size_t)n;
        }
    }
    char *marker = legacy ? strstr(message, "descendant=") : message;
    assert(marker && !strncmp(marker, "descendant=", 11u));
    DWORD pid = (DWORD)strtoul(marker + 11u, NULL, 10);
    HANDLE descendant = OpenProcess(SYNCHRONIZE, FALSE, pid);
    assert(descendant);
    while (!snag_child_exited(&child)) {
        assert(snag_monotonic_ms() < deadline);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(WaitForSingleObject(descendant, 0) == WAIT_TIMEOUT);
    struct snag_child_event quiet = {&child, 0u, SNAG_CHILD_READ, 0};
    if (legacy) {
        while (snag_child_wait(&quiet, 1u, SNAG_WAKE_INVALID, 20) > 0) {
            assert(snag_monotonic_ms() < deadline);
            assert(snag_child_read(&child, 0u, message, sizeof(message)) > 0);
        }
    } else
        assert(snag_child_wait(&quiet, 1u, SNAG_WAKE_INVALID, 20) == 0);
    snag_child_signal(&child, SNAG_CHILD_KILL);
    assert(WaitForSingleObject(descendant, 1000u) == WAIT_OBJECT_0 && CloseHandle(descendant));
    assert(snag_child_reap(&child) == 0 && child.exit_code == 0);
    snag_child_free(&child);
    snag_environment_entries_free(env);
    free(executable);
    free(directory);
}

#ifdef SNAG_LEGACY_PTY
static void
test_legacy_collector_failure(void)
{
    char *program = snag_program_path(NULL), *directory = snag_realpath(".");
    wchar_t image[32768];
    assert(GetModuleFileNameW(NULL, image, 32768u));
    const wchar_t *name = wcsrchr(image, L'\\');
    name = name ? name + 1 : image;
    char **environment = snag_environment_entries();
    struct snag_child child;
    snag_child_init(&child);
    assert(program && directory && environment);
    assert(snag_child_spawn_legacy_pty(&child, program, "wait", directory, environment) == 0);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0), broker = NULL;
    PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
    assert(snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry));
    do {
        if (entry.th32ParentProcessID == GetCurrentProcessId() &&
            !_wcsicmp(entry.szExeFile, name)) {
            assert(!broker);
            broker = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
            assert(broker);
        }
    } while (Process32NextW(snapshot, &entry));
    assert(CloseHandle(snapshot) && broker && TerminateProcess(broker, 125u));
    assert(WaitForSingleObject(broker, 2000u) == WAIT_OBJECT_0 && CloseHandle(broker));
    struct snag_child_event output = {&child, 0u, SNAG_CHILD_READ, 0};
    assert(snag_child_wait(&output, 1u, SNAG_WAKE_INVALID, 2000) > 0 && output.revents);
    char bytes[4096];
    assert(snag_child_read(&child, 0u, bytes, sizeof(bytes)) < 0 && errno == EIO);
    snag_child_free(&child);
    snag_environment_entries_free(environment);
    free(directory);
    free(program);
}

static void
test_legacy_console_interrupt(void)
{
    char *program = snag_program_path(NULL), *directory = snag_realpath(".");
    char **environment = snag_environment_entries();
    struct snag_child child;
    snag_child_init(&child);
    assert(program && directory && environment);
    assert(snag_child_spawn_legacy_pty(
               &child, program, "interrupt-ready", directory, environment) == 0);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    char ready[4096] = {0};
    size_t used = 0;
    /* CreateProcess returns before the command attaches its control handler. */
    while (!strstr(ready, "interrupt-ready")) {
        assert(snag_monotonic_ms() < deadline && used < sizeof(ready) - 1u);
        struct snag_child_event output = {&child, 0u, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(&output, 1u, SNAG_WAKE_INVALID, 20) >= 0);
        if (output.revents) {
            ssize_t n = snag_child_read(&child, 0u, ready + used, sizeof(ready) - used - 1u);
            assert(n > 0);
            used += (size_t)n;
        }
    }
    snag_child_signal(&child, SNAG_CHILD_INTERRUPT);
    deadline = snag_monotonic_ms() + 5000u;
    for (;;) {
        assert(snag_monotonic_ms() < deadline);
        struct snag_child_event output = {&child, 0u, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(&output, 1u, SNAG_WAKE_INVALID, 20) >= 0);
        if (!output.revents) continue;
        char bytes[4096];
        ssize_t n = snag_child_read(&child, 0u, bytes, sizeof(bytes));
        assert(n >= 0);
        if (!n) break;
    }
    assert(snag_child_reap(&child) == 0 && child.exit_code == 0xc000013aU);
    snag_child_free(&child);
    snag_environment_entries_free(environment);
    free(directory);
    free(program);
}
#endif

static void
test_home_environment(void)
{
    wchar_t *wide[] = {L"C:\\Program Files\\\x4e2d\\snajpagent.exe", L"", L"quoted \"value\"",
        L"\xd83d\xde00", L"*.c"};
    char **args = snag_wide_arguments(5, wide);
    assert(args && !args[5]);
    assert(!strcmp(args[0], "C:\\Program Files\\\xe4\xb8\xad\\snajpagent.exe"));
    assert(!args[1][0] && !strcmp(args[2], "quoted \"value\"") &&
           !strcmp(args[3], "\xf0\x9f\x98\x80") && !strcmp(args[4], "*.c"));
    snag_arguments_free(args);
    wchar_t *invalid[] = {L"\xd800"};
    assert(!snag_wide_arguments(1, invalid));
    const WCHAR *names[] = {L"HOME", L"USERPROFILE", L"SNAJPAGENT_TEST_ENV_UTF8"};
    WCHAR *saved[3] = {0};
    for (size_t i = 0; i < 3u; ++i) {
        DWORD size = GetEnvironmentVariableW(names[i], NULL, 0);
        if (size) {
            saved[i] = calloc(size, sizeof(*saved[i]));
            assert(saved[i] && GetEnvironmentVariableW(names[i], saved[i], size) < size);
        }
    }
    assert(SetEnvironmentVariableW(L"HOME", NULL));
    assert(SetEnvironmentVariableW(L"USERPROFILE", L"C:\\Users\\\x4e2d Space"));
    char *home = snag_home_directory();
    assert(home && !strcmp(home, "C:/Users/\xe4\xb8\xad Space"));
    free(home);
    assert(SetEnvironmentVariableW(L"HOME", L"D:\\Explicit\\Home"));
    home = snag_home_directory();
    assert(home && !strcmp(home, "D:/Explicit/Home"));
    free(home);
    assert(SetEnvironmentVariableW(names[2], L"token-\x4e2d-\xd83d\xde00"));
    char *value = snag_environment("SNAJPAGENT_TEST_ENV_UTF8");
    assert(value && !strcmp(value, "token-\xe4\xb8\xad-\xf0\x9f\x98\x80"));
    assert(SetEnvironmentVariableW(names[2], L"changed"));
    assert(!strcmp(value, "token-\xe4\xb8\xad-\xf0\x9f\x98\x80"));
    free(value);
    assert(SetEnvironmentVariableW(names[2], NULL));
    assert(!snag_environment("SNAJPAGENT_TEST_ENV_UTF8") && errno == ENOENT);
    for (size_t i = 0; i < 3u; ++i) {
        assert(SetEnvironmentVariableW(names[i], saved[i]));
        if (saved[i]) {
            volatile WCHAR *wipe = saved[i];
            size_t size = wcslen(saved[i]);
            for (size_t j = 0; j < size; ++j) wipe[j] = 0;
            free(saved[i]);
        }
    }
}

static int
editor_test_child(void)
{
    const WCHAR *command = GetCommandLineW();
    const WCHAR *end = wcsrchr(command, L'"'), *start;
    assert(end && !end[1]);
    start = end;
    while (start > command && start[-1] != L'"') --start;
    assert(start > command);
    size_t len = (size_t)(end - start);
    WCHAR *path = calloc(len + 1u, sizeof(*path));
    assert(path);
    memcpy(path, start, len * sizeof(*path));
    HANDLE file = CreateFileW(
        path, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(path);
    assert(file != INVALID_HANDLE_VALUE);
    DWORD written;
    assert(WriteFile(file, "edited", 6u, &written, NULL) && written == 6u && CloseHandle(file));
    return 0;
}

static void
test_native_editor(void)
{
    WCHAR temp[MAX_PATH], original[MAX_PATH], path[MAX_PATH], program[32768], editor[32768];
    DWORD old_len = GetEnvironmentVariableW(L"EDITOR", NULL, 0);
    WCHAR *old = old_len ? calloc(old_len, sizeof(*old)) : NULL;
    if (old_len) assert(old && GetEnvironmentVariableW(L"EDITOR", old, old_len) < old_len);
    assert(GetTempPathW(MAX_PATH, temp) && GetTempFileNameW(temp, L"edt", 0, original));
    assert(swprintf(path, MAX_PATH, L"%ls - \x4e2d & %%.ini", original) > 0);
    assert(MoveFileW(original, path));
    char utf8[MAX_PATH * 4u];
    assert(WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), NULL, NULL));
    assert(GetModuleFileNameW(NULL, program, 32768u));
    assert(swprintf(editor, 32768u, L"\"%ls\" --editor-test-child", program) > 0);
    assert(SetEnvironmentVariableW(L"EDITOR", editor));
    bool success;
    assert(snag_editor_run(utf8, &success, NULL, NULL, NULL, NULL) == 0 && success);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char data[6];
    DWORD got;
    assert(file != INVALID_HANDLE_VALUE && ReadFile(file, data, sizeof(data), &got, NULL));
    assert(got == sizeof(data) && !memcmp(data, "edited", sizeof(data)) && CloseHandle(file));
    assert(swprintf(editor, 32768u, L"\"%ls\" --editor-test-fail", program) > 0);
    assert(SetEnvironmentVariableW(L"EDITOR", editor));
    assert(snag_editor_run(utf8, &success, NULL, NULL, NULL, NULL) == 0 && !success);
    assert(SetEnvironmentVariableW(L"EDITOR", NULL));
    assert(snag_editor_run(utf8, &success, NULL, NULL, NULL, NULL) < 0 && errno == ENOENT);
    assert(SetEnvironmentVariableW(L"EDITOR", old));
    free(old);
    assert(DeleteFileW(path));
}

static void
check_windows_permission_copy(int fd, const wchar_t *source)
{
    struct snag_permissions permissions = {0};
    wchar_t path[MAX_PATH + 8u];
    char utf8[(MAX_PATH + 8u) * 4u];
    assert(swprintf(path, sizeof(path) / sizeof(path[0]), L"%ls-copy", source) > 0);
    assert(WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), NULL, NULL));
    int copy = snag_create_private_at(-1, utf8, true);
    assert(copy >= 0 && snag_permissions_capture(fd, &permissions) == 0);
    assert(snag_permissions_match(fd, &permissions) == 1);
    if (snag_permissions_apply(copy, &permissions) < 0) {
        (void)fprintf(stderr, "permission copy failed: errno=%d\n", errno);
        struct snag_permissions actual = {0};
        assert(snag_permissions_capture(copy, &actual) == 0);
        PSECURITY_DESCRIPTOR descriptors[] = {permissions.native, actual.native};
        for (size_t i = 0; i < 2u; ++i) {
            char *sddl = NULL;
            SECURITY_DESCRIPTOR_CONTROL control;
            DWORD revision;
            assert(ConvertSecurityDescriptorToStringSecurityDescriptorA(descriptors[i],
                SDDL_REVISION_1,
                OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                &sddl, NULL));
            assert(GetSecurityDescriptorControl(descriptors[i], &control, &revision));
            (void)fprintf(stderr, "%s control=%x %s\n", i ? "copy" : "source", control, sddl);
            LocalFree(sddl);
        }
        snag_permissions_free(&actual);
        abort();
    }
    assert(snag_permissions_match(copy, &permissions) == 1);
    assert((GetFileAttributesW(path) & FILE_ATTRIBUTE_READONLY) ==
           (GetFileAttributesW(source) & FILE_ATTRIBUTE_READONLY));
    snag_permissions_free(&permissions);
    assert(SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL));
    assert(close(copy) == 0 && DeleteFileW(path));
}

static void
test_windows_privacy(void)
{
    HANDLE token, handle;
    TOKEN_USER *user;
    DWORD size = 0;
    wchar_t temp[MAX_PATH], path[MAX_PATH], directory[MAX_PATH + 5u];
    DWORD world[SECURITY_MAX_SID_SIZE / sizeof(DWORD) + 1u];
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_WORLD_SID_AUTHORITY;
    EXPLICIT_ACCESSW entries[2] = {0};
    struct snag_file_privacy privacy;
    const DWORD rights[] = {0u, FILE_GENERIC_READ, FILE_GENERIC_WRITE,
        READ_CONTROL | SYNCHRONIZE | FILE_READ_ATTRIBUTES, FILE_GENERIC_READ};
    const bool expected[] = {true, false, false, true, true};
    DWORD count = GetTempPathW(MAX_PATH, temp);
    int fd;

    assert(count && count < MAX_PATH);
    assert(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    assert(!GetTokenInformation(token, TokenUser, NULL, 0, &size) && size);
    user = malloc(size);
    assert(user && GetTokenInformation(token, TokenUser, user, size, &size));
    assert(CloseHandle(token));
    assert(InitializeSid(world, &authority, 1u));
    *GetSidSubAuthority(world, 0u) = SECURITY_WORLD_RID;
    entries[0].grfAccessPermissions = FILE_ALL_ACCESS;
    entries[0].grfAccessMode = SET_ACCESS;
    entries[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entries[0].Trustee.ptstrName = (LPWSTR)user->User.Sid;
    entries[1].grfAccessMode = SET_ACCESS;
    entries[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entries[1].Trustee.ptstrName = (LPWSTR)world;
    assert(GetTempFileNameW(temp, L"snp", 0, path));
    handle = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | WRITE_DAC | WRITE_OWNER,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    assert(handle != INVALID_HANDLE_VALUE);
    fd = _open_osfhandle((intptr_t)handle, _O_BINARY | _O_RDWR);
    assert(fd >= 0);
    check_windows_permission_copy(fd, path);
    for (size_t i = 0; i < sizeof(rights) / sizeof(rights[0]); ++i) {
        PACL acl = NULL;
        entries[1].grfAccessPermissions = rights[i];
        entries[1].grfInheritance =
            i == 4u ? SUB_CONTAINERS_AND_OBJECTS_INHERIT | INHERIT_ONLY : NO_INHERITANCE;
        assert(SetEntriesInAclW(rights[i] ? 2u : 1u, entries, NULL, &acl) == ERROR_SUCCESS);
        assert(SetSecurityInfo(handle, SE_FILE_OBJECT,
                   OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                       PROTECTED_DACL_SECURITY_INFORMATION,
                   user->User.Sid, NULL, acl, NULL) == ERROR_SUCCESS);
        LocalFree(acl);
        assert(snag_fd_privacy(fd, &privacy) == 0);
        assert(privacy.real_owner && privacy.effective_owner);
        assert(privacy.private_access == expected[i]);
        check_windows_permission_copy(fd, path);
    }
    assert(SetSecurityInfo(handle, SE_FILE_OBJECT,
               DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, NULL,
               NULL) == ERROR_SUCCESS);
    assert(SetFileAttributesW(path, FILE_ATTRIBUTE_READONLY));
    assert(snag_fd_privacy(fd, &privacy) == 0 && !privacy.private_access);
    check_windows_permission_copy(fd, path);
    assert(SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL));
    assert(_close(fd) == 0);
    assert(DeleteFileW(path));

    assert(swprintf(directory, sizeof(directory) / sizeof(directory[0]), L"%ls-dir", path) > 0);
    assert(CreateDirectoryW(directory, NULL));
    handle = CreateFileW(directory, READ_CONTROL | WRITE_DAC | WRITE_OWNER,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    assert(handle != INVALID_HANDLE_VALUE);
    PACL acl = NULL;
    assert(SetEntriesInAclW(1u, entries, NULL, &acl) == ERROR_SUCCESS);
    assert(SetSecurityInfo(handle, SE_FILE_OBJECT,
               OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                   PROTECTED_DACL_SECURITY_INFORMATION,
               user->User.Sid, NULL, acl, NULL) == ERROR_SUCCESS);
    LocalFree(acl);
    fd = _open_osfhandle((intptr_t)handle, _O_BINARY | _O_RDONLY);
    assert(fd >= 0);
    assert(snag_fd_privacy(fd, &privacy) == 0 && privacy.private_access && privacy.effective_owner);
    assert(_close(fd) == 0);
    assert(RemoveDirectoryW(directory));
    free(user);
}
#endif

#ifdef _WIN32
struct lock_waiter {
    int fd;
    HANDLE ready;
};

static unsigned int __stdcall
wait_for_lock(void *opaque)
{
    struct lock_waiter *waiter = opaque;

    assert(snag_lock_file(waiter->fd, false) < 0 && errno == EAGAIN);
    assert(SetEvent(waiter->ready));
    assert(snag_lock_file(waiter->fd, true) == 0);
    assert(close(waiter->fd) == 0);
    return 0u;
}

struct directory_waiter {
    int fd;
    bool abandon;
    struct snag_directory_lock lock;
};

static unsigned int __stdcall
try_directory_lock(void *opaque)
{
    struct directory_waiter *waiter = opaque;
    int rc = snag_directory_lock_acquire(waiter->fd, &waiter->lock);

    if (waiter->abandon)
        assert(rc == 0); /* Leave it owned to test abandoned-writer recovery. */
    else
        assert(rc < 0 && errno == EAGAIN && waiter->lock.fd == -1);
    return 0u;
}
#endif

static void
test_directory_lock(const char *path, int fd)
{
    struct snag_directory_lock lock = {.fd = -1}, other = {.fd = -1};
    snag_file_info info;
    int second = snag_open_read(path, true);

    assert(second >= 0 && snag_directory_lock_acquire(fd, &lock) == 0);
#ifdef _WIN32
    struct directory_waiter waiter = {.fd = second, .lock = {.fd = -1}};
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, try_directory_lock, &waiter, 0, NULL);
    DWORD status;
    assert(thread && WaitForSingleObject(thread, 5000u) == WAIT_OBJECT_0);
    assert(GetExitCodeThread(thread, &status) && status == 0 && CloseHandle(thread));
#else
    assert(snag_directory_lock_acquire(second, &other) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK) && other.fd == -1);
#endif
    assert(snag_directory_lock_release(&lock) == 0);
    assert(snag_fstat(fd, &info) == 0 && S_ISDIR(info.st_mode));
    assert(snag_directory_lock_acquire(second, &other) == 0);
    assert(snag_directory_lock_release(&other) == 0);
#ifdef _WIN32
    waiter.abandon = true;
    thread = (HANDLE)_beginthreadex(NULL, 0, try_directory_lock, &waiter, 0, NULL);
    assert(thread && WaitForSingleObject(thread, 5000u) == WAIT_OBJECT_0);
    assert(GetExitCodeThread(thread, &status) && status == 0 && CloseHandle(thread));
    assert(snag_directory_lock_acquire(fd, &lock) == 0);
    assert(CloseHandle(waiter.lock.mutex));
    assert(snag_directory_lock_release(&lock) == 0);
#endif
    assert(close(second) == 0 && snag_directory_lock_release(&lock) == 0);
    assert(snag_directory_lock_acquire(-1, &lock) < 0 && errno == EBADF);
}

static void
test_file_lock(int dirfd)
{
    int fd = snag_create_private_at(dirfd, "lock-test", true);

    assert(fd >= 0 && snag_lock_file(fd, false) == 0);
#ifdef _WIN32
    struct lock_waiter waiter = {.fd = snag_create_private_at(dirfd, "lock-test", false),
        .ready = CreateEventW(NULL, TRUE, FALSE, NULL)};
    assert(waiter.fd >= 0 && waiter.ready);
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, wait_for_lock, &waiter, 0, NULL);
    DWORD status;
    assert(thread && WaitForSingleObject(waiter.ready, 5000u) == WAIT_OBJECT_0);
    assert(WaitForSingleObject(thread, 100u) == WAIT_TIMEOUT);
    assert(close(fd) == 0);
    assert(WaitForSingleObject(thread, 5000u) == WAIT_OBJECT_0);
    assert(GetExitCodeThread(thread, &status) && status == 0u);
    assert(CloseHandle(thread) && CloseHandle(waiter.ready));
#else
    int ready[2], status;
    char byte;
    assert(pipe(ready) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(close(ready[0]) == 0 && close(fd) == 0);
        fd = snag_create_private_at(dirfd, "lock-test", false);
        assert(fd >= 0 && snag_lock_file(fd, false) < 0 && errno == EAGAIN);
        assert(write(ready[1], "r", 1u) == 1);
        assert(snag_lock_file(fd, true) == 0 && close(fd) == 0);
        _exit(0);
    }
    assert(close(ready[1]) == 0 && read(ready[0], &byte, 1u) == 1 && byte == 'r');
    assert(waitpid(child, &status, WNOHANG) == 0);
    assert(close(fd) == 0 && close(ready[0]) == 0);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
    fd = snag_create_private_at(dirfd, "lock-test", false);
    assert(fd >= 0 && snag_lock_file(fd, true) == 0 && close(fd) == 0);
    assert(snag_unlink_at(dirfd, "lock-test", false) == 0);
    assert(snag_lock_file(-1, false) < 0 && errno == EBADF);
}

static void
test_private_directory(void)
{
    char *cwd = snag_realpath("."), *after, *root, *child, *renamed;
    char *nested, *absolute;
    struct snag_file_privacy privacy;
    int fd;
#ifdef _WIN32
    wchar_t temp[MAX_PATH], wide[MAX_PATH];
    char path[MAX_PATH * 4u];
    assert(snag_open_read(NULL, false) == -1 && errno == EINVAL);
    assert(snag_open_read("NUL", false) == -1 && errno == EACCES);
    char *device = snag_path_join(cwd, "NUL");
    assert(device && snag_open_read(device, false) == -1 && errno == EACCES);
    free(device);
    assert(snag_open_read("//./pipe/snajpagent-test", false) == -1 && errno == EINVAL);
    DWORD count = GetTempPathW(MAX_PATH, temp);
    assert(count && count < MAX_PATH);
    assert(GetTempFileNameW(temp, L"snp", 0, wide));
    assert(DeleteFileW(wide));
    assert(WideCharToMultiByte(CP_UTF8, 0, wide, -1, path, sizeof(path), NULL, NULL));
    assert(snag_mkdir_private(path) == 0);
    root = snag_realpath(path);
    HANDLE handle = CreateFileW(wide, FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    assert(handle != INVALID_HANDLE_VALUE);
    fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
#else
    const char *temp = getenv("TMPDIR");
    char *pattern = snag_path_join(temp ? temp : "/tmp", "snag-private-dir-XXXXXX");
    assert(pattern && mkdtemp(pattern));
    root = snag_realpath(pattern);
    free(pattern);
    fd = snag_open_read(root, true);
#endif
    assert(cwd && root && fd >= 0);
    snag_file_info root_info, path_info;
    assert(snag_fstat(fd, &root_info) == 0 && S_ISDIR(root_info.st_mode));
    assert(snag_stat(root, &path_info) == 0 && root_info.st_dev == path_info.st_dev &&
           root_info.st_ino == path_info.st_ino);
    assert(snag_fd_privacy(fd, &privacy) == 0 && privacy.effective_owner && privacy.private_access);
    assert(snag_fsync(fd) == 0);
    {
        const char bytes[] = {'a', '\n', '\0', '\x1a', 'z'};
        char received[sizeof(bytes)];
        char *data = snag_path_join(root, "data"), *alias = snag_path_join(root, "alias");
        int file = snag_create_private_at(fd, "data", true);
        assert(data && alias && file >= 0);
#ifndef _WIN32
        int file_flags = fcntl(file, F_GETFD);
        assert(file_flags >= 0 && (file_flags & FD_CLOEXEC) != 0);
#endif
        assert(snag_fd_privacy(file, &privacy) == 0 && privacy.effective_owner &&
               privacy.private_access);
        assert(snag_write_full(file, bytes, sizeof(bytes)) == 0);
        snag_file_info info, linked;
        assert(
            snag_fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == sizeof(bytes));
        assert(snag_lstat_at(fd, "data", &linked) == 0 && linked.st_dev == info.st_dev &&
               linked.st_ino == info.st_ino && linked.st_size == sizeof(bytes));
        assert(snag_sync_file(file) == 0 && close(file) == 0);
        errno = 0;
        assert(snag_create_private_at(fd, "data", true) == -1 && errno == EEXIST);
        file = snag_create_private_at(fd, "data", false);
        assert(file >= 0);
        assert(read(file, received, sizeof(received)) == sizeof(received));
        assert(memcmp(bytes, received, sizeof(bytes)) == 0);
#ifdef _WIN32
        DWORD returned;
        assert(DeviceIoControl(
            (HANDLE)_get_osfhandle(file), FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &returned, NULL));
#endif
        assert(snag_truncate(file, INT64_C(5368709120)) == 0);
        assert(snag_fstat(file, &linked) == 0 && linked.st_size == INT64_C(5368709120));
        assert(snag_seek(file, INT64_C(5368709119), SEEK_SET) == INT64_C(5368709119));
        assert(snag_write_full(file, "z", 1u) == 0);
        assert(snag_pread(file, received, 1u, INT64_C(5368709119)) == 1 && received[0] == 'z');
        assert(snag_seek(file, 0, SEEK_CUR) == INT64_C(5368709120));
        assert(snag_truncate(file, sizeof(bytes)) == 0);
        assert(snag_seek(file, 2, SEEK_SET) == 2);
        assert(snag_pread(file, received, sizeof(received), 0) == sizeof(received));
        assert(!memcmp(bytes, received, sizeof(bytes)) && snag_seek(file, 0, SEEK_CUR) == 2);
        assert(snag_pread(file, received, 1u, INT64_C(5368709120)) == 0);
        ssize_t negative_read = snag_pread(file, received, 1u, -1);
        if (negative_read != -1 || errno != EINVAL)
            fprintf(stderr, "negative pread: rc=%ld errno=%d\n", (long)negative_read, errno);
        assert(negative_read == -1 && errno == EINVAL);
        assert(snag_pread(file, received, 0u, -1) == -1 && errno == EINVAL);
        assert(snag_truncate(file, -1) == -1 && errno == EINVAL);
        assert(snag_truncate(file, INT64_MIN) == -1 && errno == EINVAL);
        assert(snag_fstat(file, &linked) == 0 && linked.st_size == sizeof(bytes));
        assert(snag_seek(file, 0, SEEK_CUR) == 2);
        assert(snag_pread(-1, received, 1u, 0) == -1 && errno == EBADF);
        assert(snag_truncate(-1, 0) == -1 && errno == EBADF);
        assert(close(file) == 0);
        file = snag_open_read_at(fd, "data", false);
        assert(file >= 0 && read(file, received, sizeof(received)) == sizeof(received));
        assert(memcmp(bytes, received, sizeof(bytes)) == 0);
        assert(!snag_directory_open(file) && errno == ENOTDIR);
        assert(snag_fstat(file, &info) == 0);
        assert(close(file) == 0);
#ifndef _WIN32
        assert(snag_open_read_at(fd, "data", true) == -1 && errno == ENOTDIR);
#endif
        file = snag_open_read_security_at(fd, "data", false);
        assert(file >= 0 && snag_fd_privacy(file, &privacy) == 0 && privacy.private_access);
        assert(read(file, received, sizeof(received)) == sizeof(received));
        assert(memcmp(bytes, received, sizeof(bytes)) == 0 && close(file) == 0);
        assert(snag_link_at(fd, "data", fd, "alias") == 0);
        assert(snag_link_at(fd, "data", fd, "alias") == -1 && errno == EEXIST);
        assert(snag_stat(data, &info) == 0 && snag_stat(alias, &linked) == 0);
        assert(info.st_ino == linked.st_ino && info.st_dev == linked.st_dev && info.st_nlink == 2u);
        assert(snag_open_private_append_at(fd, "data", false) == -1 && errno == EACCES);
        assert(snag_open_history(data) == -1 && errno == EACCES);
        errno = 0;
        int rejected = snag_create_private_at(fd, "data", false);
        if (rejected != -1 || errno != EACCES) {
            int error = errno;
            (void)fprintf(stderr, "hardlink rejection: fd=%d errno=%d\n", rejected, error);
#ifdef _WIN32
            HANDLE inspect = CreateFileA(data, FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0,
                NULL);
            BY_HANDLE_FILE_INFORMATION info;
            if (inspect != INVALID_HANDLE_VALUE) {
                if (GetFileInformationByHandle(inspect, &info))
                    (void)fprintf(stderr, "file links=%lu attributes=%lu\n", info.nNumberOfLinks,
                        info.dwFileAttributes);
                (void)CloseHandle(inspect);
            }
#endif
            errno = error;
        }
        assert(rejected == -1 && errno == EACCES);
        assert(snag_unlink_at(fd, "alias", false) == 0);
#ifdef _WIN32
        assert(test_create_symbolic_link(alias, data, 0));
#else
        assert(symlink(data, alias) == 0);
#endif
        char *resolved_alias = snag_realpath(alias), *resolved_data = snag_realpath(data);
        assert(resolved_alias && resolved_data && !strcmp(resolved_alias, resolved_data));
        free(resolved_alias);
        free(resolved_data);
        assert(snag_lstat(alias, &linked) == 0 && S_ISLNK(linked.st_mode));
        assert(snag_open_read_at(fd, "alias", false) == -1);
        assert(snag_open_private_append_at(fd, "alias", false) == -1);
        assert(snag_open_history(alias) == -1);
        file = snag_open_secret_file(alias);
        assert(file >= 0 && read(file, received, sizeof(received)) == sizeof(received));
#ifndef _WIN32
        file_flags = fcntl(file, F_GETFD);
        assert(file_flags >= 0 && (file_flags & FD_CLOEXEC) != 0);
#endif
        assert(!memcmp(bytes, received, sizeof(bytes)) && close(file) == 0);
        assert(snag_stat(alias, &linked) == 0 && S_ISREG(linked.st_mode) &&
               linked.st_dev == info.st_dev && linked.st_ino == info.st_ino);
        assert(snag_unlink_at(fd, "alias", false) == 0);
        assert(snag_stat(data, &linked) == 0 && S_ISREG(linked.st_mode));
#ifdef _WIN32
        assert(SetNamedSecurityInfoA(data, SE_FILE_OBJECT,
                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL,
                   NULL, NULL) == ERROR_SUCCESS);
#else
        assert(chmod(data, 0644) == 0);
#endif
        errno = 0;
        assert(snag_create_private_at(fd, "data", false) == -1 && errno == EACCES);
        file = snag_open_history(data);
        assert(file >= 0 && snag_fd_privacy(file, &privacy) == 0 && privacy.effective_owner &&
               privacy.private_access);
        assert(read(file, received, sizeof(received)) == sizeof(received));
        assert(!memcmp(bytes, received, sizeof(bytes)));
        assert(lseek(file, 0, SEEK_SET) == 0 && snag_write_full(file, "z", 1u) == 0);
        assert(snag_fstat(file, &linked) == 0 && linked.st_size == sizeof(bytes) + 1u);
        assert(close(file) == 0);
#ifndef _WIN32
        if (geteuid() == 0) {
            assert(chown(data, 1u, (gid_t)-1) == 0);
            assert(snag_open_history(data) == -1 && errno == EACCES);
            assert(chown(data, 0u, (gid_t)-1) == 0);
        }
#endif
        assert(snag_unlink_at(fd, "data", false) == 0);
        free(data);
        free(alias);
    }
    child = snag_path_join(root, "child");
    renamed = snag_path_join(root, "renamed");
    absolute = snag_path_join(root, "absolute");
    assert(child && renamed && absolute);
    assert(snag_mkdir_private_at(fd, "child") == 0);
    errno = 0;
    assert(snag_mkdir_private_at(fd, "child") == -1 && errno == EEXIST);
    errno = 0;
    assert(snag_mkdir_private_at(-1, "relative") == -1 && errno == EBADF);
    assert(snag_mkdir_private_at(-1, absolute) == 0);
    {
        char *source = snag_path_join(absolute, "source");
        char *target = snag_path_join(absolute, "target");
        assert(source && target);
        int file = snag_create_private_at(-1, source, true);
        assert(file >= 0 && close(file) == 0);
        file = snag_open_read_at(-1, source, false);
        assert(file >= 0 && close(file) == 0);
        assert(snag_lstat_at(-1, source, &path_info) == 0);
        assert(snag_link_at(-1, source, -1, target) == 0);
        assert(snag_unlink_at(-1, source, false) == 0);
        assert(snag_rename_at(-1, target, -1, source) == 0);
        assert(snag_unlink_at(-1, source, false) == 0);
        errno = 0;
        assert(snag_lstat_at(-1, "relative", &path_info) == -1 && errno == EBADF);
        errno = 0;
        assert(snag_unlink_at(-1, "relative", false) == -1 && errno == EBADF);
        errno = 0;
        assert(snag_link_at(-1, "relative", -1, target) == -1 && errno == EBADF);
        errno = 0;
        assert(snag_rename_at(-1, "relative", -1, target) == -1 && errno == EBADF);
        free(source);
        free(target);
    }
    errno = 0;
    assert(snag_unlink_at(fd, "child", false) == -1 && (errno == EISDIR || errno == EPERM));
    assert(snag_rename_at(fd, "child", fd, "renamed") == 0);
    assert(snag_unlink_at(fd, "renamed", true) == 0);
    assert(snag_unlink_at(-1, absolute, true) == 0);
    {
        int source = snag_create_private_at(fd, "source", true);
        int target = snag_create_private_at(fd, "target", true);
        assert(source >= 0 && target >= 0);
        assert(snag_write_full(source, "original", 8u) == 0);
        assert(close(source) == 0 && close(target) == 0);
        assert(snag_rename_at(fd, "source", fd, "target") == 0);
        assert(snag_lstat_at(fd, "target", &path_info) == 0 && path_info.st_size == 8);
        errno = 0;
        assert(snag_rename_at(fd, "missing", fd, "target") == -1 && errno == ENOENT);
        assert(snag_lstat_at(fd, "target", &path_info) == 0 && path_info.st_size == 8);
        assert(snag_unlink_at(fd, "target", false) == 0);
    }
    free(child);
    free(renamed);
    free(absolute);
    renamed = malloc(strlen(root) + 9u);
    assert(renamed);
    (void)sprintf(renamed, "%s-renamed", root);
    {
        unsigned char received[5];
        const unsigned char expected[] = {'a', '\r', '\n', '\0', 'b'};
        assert(snag_open_private_append_at(fd, "journal", false) < 0 && errno == ENOENT);
        int file = snag_open_private_append_at(fd, "journal", true);
        assert(file >= 0 && snag_write_full(file, expected, 3u) == 0 && close(file) == 0);
        assert(snag_open_private_append_at(fd, "journal", true) < 0 && errno == EEXIST);
        file = snag_open_private_append_at(fd, "journal", false);
        assert(file >= 0 && lseek(file, 0, SEEK_SET) == 0);
        assert(snag_write_full(file, expected + 3u, 2u) == 0 && close(file) == 0);
        file = snag_open_read_security_at(fd, "journal", false);
        assert(file >= 0 && read(file, received, sizeof(received)) == sizeof(received));
        assert(!memcmp(expected, received, sizeof(expected)) && close(file) == 0);
        assert(snag_unlink_at(fd, "journal", false) == 0);
    }
    test_file_lock(fd);
    {
        unsigned char bytes[] = {'x', '\r', '\n', 0x1au};
        unsigned char received[sizeof(bytes)];
#ifndef _WIN32
        mode_t mask = umask(0027);
#endif
        int file = snag_create_output_at(fd, "output");
        assert(file >= 0 && snag_write_full(file, bytes, sizeof(bytes)) == 0);
        assert(snag_fstat(file, &path_info) == 0 && close(file) == 0);
#ifndef _WIN32
        assert((path_info.st_mode & 0777u) == 0640u);
        (void)umask(mask);
#endif
        assert(snag_create_output_at(fd, "output") < 0 && errno == EEXIST);
        file = snag_open_read_at(fd, "output", false);
        assert(file >= 0 && read(file, received, sizeof(received)) == sizeof(received));
        assert(!memcmp(bytes, received, sizeof(bytes)) && close(file) == 0);
        assert(snag_unlink_at(fd, "output", false) == 0);
    }
    test_directory_lock(root, fd);
#ifndef _WIN32
    {
        struct snag_permissions permissions = {0};
        mode_t mask = umask(0777);
        int file = snag_create_private_at(fd, "permissions", true);
        (void)umask(mask);
        assert(
            file >= 0 && snag_fstat(file, &path_info) == 0 && (path_info.st_mode & 0777u) == 0600u);
        const mode_t modes[] = {0u, 0400u, 0640u, 0751u};
        for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
            assert(fchmod(file, modes[i]) == 0);
            assert(snag_permissions_capture(file, &permissions) == 0);
            assert(snag_permissions_match(file, &permissions) == 1);
            assert(fchmod(file, modes[i] ^ 0100u) == 0);
            assert(snag_permissions_match(file, &permissions) == 0);
            assert(snag_permissions_apply(file, &permissions) == 0);
            assert(snag_permissions_match(file, &permissions) == 1);
            snag_permissions_free(&permissions);
        }
        assert(close(file) == 0 && snag_unlink_at(fd, "permissions", false) == 0);
    }
#endif
    assert(rename(root, renamed) == 0);
    assert(snag_fstat(fd, &path_info) == 0 && path_info.st_ino == root_info.st_ino);
    {
        char long_name[512] = "unicode-";
#ifdef _WIN32
        size_t repetitions = 130u;
#else
        size_t repetitions = 20u;
#endif
        for (size_t i = 0u; i < repetitions; ++i) strcat(long_name, "\xe4\xb8\xad");
        strcat(long_name, "-\xf0\x9f\x98\x80");
        int file = snag_create_private_at(fd, long_name, true);
        assert(file >= 0 && close(file) == 0);
        int read_fd = snag_open_read_at(fd, ".", true);
        struct snag_directory *dir = snag_directory_open(read_fd);
        const char *entry;
        size_t found = 0u;
        assert(read_fd >= 0 && dir);
        assert(snag_fstat(read_fd, &path_info) == 0);
        assert(path_info.st_dev == root_info.st_dev && path_info.st_ino == root_info.st_ino);
        assert(snag_lstat_at(read_fd, long_name, &path_info) == 0);
        errno = 0;
        while ((entry = snag_directory_next(dir)))
            if (strcmp(entry, ".") && strcmp(entry, "..")) {
                assert(strcmp(entry, long_name) == 0);
                ++found;
            }
        assert(errno == 0 && found == 1u);
        assert(snag_directory_close(dir) == 0);
        errno = 0;
        assert(snag_fstat(read_fd, &path_info) == -1 && errno == EBADF);
        assert(snag_unlink_at(fd, long_name, false) == 0);
        read_fd = snag_open_read_security_at(fd, ".", true);
        assert(read_fd >= 0 && snag_fd_privacy(read_fd, &privacy) == 0 && privacy.private_access);
        assert(snag_fstat(read_fd, &path_info) == 0);
        assert(path_info.st_dev == root_info.st_dev && path_info.st_ino == root_info.st_ino);
        dir = snag_directory_open(read_fd);
        assert(dir);
        while ((entry = snag_directory_next(dir)))
            assert(!strcmp(entry, ".") || !strcmp(entry, ".."));
        assert(errno == 0 && snag_directory_close(dir) == 0);
    }
    assert(snag_mkdir_private_at(fd, "after-rename") == 0);
    nested = snag_path_join(renamed, "after-rename");
    {
        int file = snag_create_private_at(fd, "after-rename/data", true);
        assert(file >= 0 && snag_write_full(file, "held", 4u) == 0);
#ifndef _WIN32
        int flags = fcntl(file, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC) != 0);
        assert(snag_open_read_at(file, "child", false) < 0 && errno == ENOTDIR);
        assert(snag_open_read_at(-1, "child", false) < 0 && errno == EBADF);
        assert(snag_open_read_at(fd, "", false) < 0 && errno == ENOENT);
#endif
        assert(close(file) == 0);
        assert(snag_link_at(fd, "after-rename/data", fd, "after-rename/link") == 0);
        assert(snag_rename_at(fd, "after-rename/link", fd, "after-rename/moved") == 0);
        assert(snag_lstat_at(fd, "after-rename/moved", &path_info) == 0 && path_info.st_size == 4);
        file = snag_open_read_at(fd, "after-rename/moved", false);
        char received[4];
        assert(file >= 0 && read(file, received, sizeof(received)) == sizeof(received));
        assert(!memcmp(received, "held", sizeof(received)) && close(file) == 0);
        assert(snag_unlink_at(fd, "after-rename/moved", false) == 0);
        assert(snag_unlink_at(fd, "after-rename/data", false) == 0);
    }
    assert(nested && rmdir(nested) == 0);
    free(nested);
    assert(close(fd) == 0);
    assert(rmdir(renamed) == 0);
    after = snag_realpath(".");
    assert(after && strcmp(cwd, after) == 0);
    free(after);
    free(cwd);
    free(root);
    free(renamed);
}

static void
test_realpath(void)
{
#ifdef _WIN32
    const wchar_t pair[] = {L'A', 0xd83d, 0xde00, 0};
    const wchar_t embedded[] = {L'a', 0, L'b'};
    const wchar_t invalid[][3] = {{0xd800, 0, 0}, {0xdc00, 0, 0}, {0xd800, L'x', 0}};
    char converted[8];
    assert(snag_utf16_to_utf8(NULL, 0, NULL, 0) == 0);
    assert(snag_utf16_to_utf8(NULL, 1, NULL, 0) == -1 && errno == EINVAL);
    assert(snag_utf16_to_utf8(pair, 4, NULL, 0) == 6);
    assert(snag_utf16_to_utf8(pair, 4, converted, sizeof(converted)) == 6);
    assert(!memcmp(converted, "A\xf0\x9f\x98\x80", 6));
    memset(converted, 'X', sizeof(converted));
    assert(snag_utf16_to_utf8(pair, 4, converted, 4) == -1 && errno == E2BIG);
    assert(converted[4] == 'X');
    assert(snag_utf16_to_utf8(embedded, 3, converted, sizeof(converted)) == 3);
    assert(!memcmp(converted, "a\0b", 3));
    for (size_t i = 0; i < 3u; ++i) assert(!snag_wide_to_utf8(invalid[i]) && errno == EILSEQ);
    assert(!snag_utf8_to_wide("\xed\xa0\x80") && errno == EILSEQ);
    wchar_t *roundtrip = snag_utf8_to_wide("A\xf0\x9f\x98\x80");
    assert(roundtrip && !memcmp(roundtrip, pair, sizeof(pair)));
    free(roundtrip);
#endif
    char *path = snag_realpath(".");
    char *again;

    assert(path && snag_path_root_len(path));
#ifdef _WIN32
    assert(!strchr(path, '\\'));
#endif
    again = snag_realpath(path);
    assert(again && strcmp(path, again) == 0);
    free(again);
    free(path);
    errno = 0;
    assert(!snag_realpath(NULL) && errno == EINVAL);
    errno = 0;
    assert(!snag_realpath("") && errno == ENOENT);
#ifdef _WIN32
    wchar_t temp[MAX_PATH], source[MAX_PATH], target[MAX_PATH + 16];
    char input[MAX_PATH * 4u + 64u];
    DWORD count = GetTempPathW(MAX_PATH, temp);
    assert(count && count < MAX_PATH);
    assert(GetTempFileNameW(temp, L"snp", 0, source));
    assert(
        swprintf(target, sizeof(target) / sizeof(target[0]), L"%ls-\u03b1-\U0001f600", source) > 0);
    assert(MoveFileW(source, target));
    assert(WideCharToMultiByte(CP_UTF8, 0, target, -1, input, sizeof(input), NULL, NULL));
    path = snag_realpath(input);
    assert(path && strstr(path, "-\xce\xb1-\xf0\x9f\x98\x80"));
    assert(snag_utf8_valid((const unsigned char *)path, strlen(path), true));
    assert(DeleteFileW(target));
    free(path);
    errno = 0;
    assert(!snag_realpath(input) && errno == ENOENT);
#endif
}

#ifdef _WIN32
static int
cancel_console_output(void *opaque)
{
    unsigned int *calls = opaque;
    ++*calls;
    if (*calls < 2u) return 0;
    errno = ECANCELED;
    return -1;
}

static int
broker_orphan_ready(void *event)
{
    assert(SetEvent(event));
    return 0;
}

struct input_orphan_ready {
    HANDLE event;
    unsigned int calls;
};

static int
input_orphan_checkpoint(void *opaque)
{
    struct input_orphan_ready *ready = opaque;
    /* The first read checkpoint registers ownership before sending the op. */
    if (++ready->calls > 1u) assert(SetEvent(ready->event));
    return 0;
}

static int
broker_orphan_child(const char *value, bool spawn, bool input, bool legacy)
{
    char *end;
    unsigned long long number = strtoull(value, &end, 10);
    assert(*value && !*end && number && (uintptr_t)number == number);
    HANDLE event = (HANDLE)(uintptr_t)number;
    if (spawn) {
        char *program = snag_program_path(NULL), *directory = snag_realpath(".");
        char **environment = snag_environment_entries();
        struct snag_child child;
        snag_child_init(&child);
        assert(program && directory && environment);
#ifdef SNAG_LEGACY_PTY
        if (legacy)
            assert(
                snag_child_spawn_legacy_pty(&child, program, "flood", directory, environment) == 0);
        else
#else
        (void)legacy;
#endif
            assert(snag_child_spawn_isolated(&child, program, "wait", directory, environment) == 0);
        if (legacy) {
            struct snag_child_event output = {&child, 0u, SNAG_CHILD_READ, 0};
            assert(snag_child_wait(&output, 1u, SNAG_WAKE_INVALID, 3000) > 0 && output.revents);
        }
        assert(SetEvent(event));
        Sleep(10000u);
        snag_child_free(&child);
        snag_environment_entries_free(environment);
        free(directory);
        free(program);
        return 1;
    }
    int pair[2], sink = _open("NUL", _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    struct snag_output_broker *broker = NULL;
    assert(sink >= 0 && snag_output_broker_write(&broker, sink, "ready", 5u, NULL, NULL) == 0);
    if (input) {
        wchar_t text[4];
        struct input_orphan_ready ready = {.event = event};
        assert(close(sink) == 0);
        (void)snag_input_broker_read(&broker, text, 4u, input_orphan_checkpoint, &ready);
        snag_output_broker_close(broker);
        return 1;
    }
    assert(close(sink) == 0 && _pipe(pair, 4096u, _O_BINARY | _O_NOINHERIT) == 0);
    unsigned char output[65536];
    memset(output, 'x', sizeof(output));
    (void)snag_output_broker_write(
        &broker, pair[1], output, sizeof(output), broker_orphan_ready, event);
    snag_output_broker_close(broker);
    return 1;
}

static void
test_broker_parent_death(bool spawn, bool input, bool legacy)
{
    SECURITY_ATTRIBUTES security = {sizeof(security), NULL, TRUE};
    HANDLE ready = CreateEventW(&security, TRUE, FALSE, NULL);
    wchar_t program[32768], command[32768];
    DWORD length = GetModuleFileNameW(NULL, program, 32768u);
    assert(ready && length && length < 32768u);
    const wchar_t *name = wcsrchr(program, L'\\');
    name = name ? name + 1 : program;
    assert(swprintf(command, 32768u, L"\"%ls\" --%ls-orphan %llu", program,
               legacy  ? L"pty"
               : spawn ? L"spawn"
               : input ? L"input"
                       : L"broker",
               (unsigned long long)(uintptr_t)ready) > 0);
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    assert(CreateProcessW(program, command, NULL, NULL, TRUE, CREATE_NEW_PROCESS_GROUP, NULL, NULL,
        &startup, &child));
    assert(CloseHandle(child.hThread));
    assert(WaitForSingleObject(ready, 5000u) == WAIT_OBJECT_0 && CloseHandle(ready));
    if (legacy)
        assert(snag_sleep_ms(2000u) == 0); /* Deliberately leave collector output undrained. */
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
    DWORD broker_id = 0;
    assert(snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry));
    do {
        if (entry.th32ParentProcessID == child.dwProcessId && !_wcsicmp(entry.szExeFile, name)) {
            assert(!broker_id);
            broker_id = entry.th32ProcessID;
        }
    } while (Process32NextW(snapshot, &entry));
    assert(broker_id);
    HANDLE process = NULL;
    if (spawn) {
        assert(Process32FirstW(snapshot, &entry));
        do {
            /* A new console can also place conhost under this helper. */
            if (entry.th32ParentProcessID == broker_id && !_wcsicmp(entry.szExeFile, name)) {
                assert(!process);
                process = OpenProcess(
                    SYNCHRONIZE | PROCESS_QUERY_INFORMATION, FALSE, entry.th32ProcessID);
                assert(process);
            }
        } while (Process32NextW(snapshot, &entry));
        assert(process);
    }
    assert(CloseHandle(snapshot));
    HANDLE broker = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION, FALSE, broker_id);
    assert(broker && TerminateProcess(child.hProcess, 77u));
    assert(
        WaitForSingleObject(child.hProcess, 2000u) == WAIT_OBJECT_0 && CloseHandle(child.hProcess));
    assert(WaitForSingleObject(broker, 2000u) == WAIT_OBJECT_0);
    DWORD status;
    assert(GetExitCodeProcess(broker, &status));
    /* An idle spawn helper may process pipe EOF before its parent watcher. */
    if (status != 125u && !(spawn && status == 0u))
        (void)fprintf(stderr, "broker parent-death spawn=%u status=%lu\n", (unsigned int)spawn,
            (unsigned long)status);
    assert((status == 125u || (spawn && status == 0u)) && CloseHandle(broker));
    if (process) {
        assert(WaitForSingleObject(process, 2000u) == WAIT_OBJECT_0);
        assert(GetExitCodeProcess(process, &status) && status == 125u && CloseHandle(process));
    }
}

static unsigned int __stdcall
interrupt_hidden_console(void *opaque)
{
    (void)opaque;
    assert(snag_sleep_ms(40u) == 0);
    assert(GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, GetCurrentProcessId()));
    return 0;
}

static void
warm_input_broker(struct snag_term_host *host, bool isolated)
{
    if (!isolated) return;
    int sink = _open("NUL", _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    assert(sink >= 0 &&
           snag_output_broker_write(&host->input_broker, sink, "ready", 5u, NULL, NULL) == 0);
    assert(close(sink) == 0 && host->input_broker);
}

static void
test_hidden_console(bool isolated)
{
    HANDLE input = (HANDLE)_get_osfhandle(0);
    struct snag_term_host host = {0};
    DWORD mode, written;
    assert(snag_term_input_capture(&host) == 0);
    assert(snag_term_input_hidden(&host) == 0);
    warm_input_broker(&host, isolated);
    assert(
        GetConsoleMode(input, &mode) && !(mode & ENABLE_ECHO_INPUT) && (mode & ENABLE_LINE_INPUT));
    const WCHAR chars[] = {0x4e2du, 0xd83du, 0xde00u, L'\r'};
    INPUT_RECORD keys[4] = {0};
    for (size_t i = 0; i < 4u; ++i) {
        keys[i].EventType = KEY_EVENT;
        keys[i].Event.KeyEvent.bKeyDown = TRUE;
        keys[i].Event.KeyEvent.wRepeatCount = 1;
        keys[i].Event.KeyEvent.uChar.UnicodeChar = chars[i];
    }
    keys[3].Event.KeyEvent.wVirtualKeyCode = VK_RETURN;
    assert(WriteConsoleInputW(input, keys, 4u, &written) && written == 4u);
    const char expected[] = "\xe4\xb8\xad\xf0\x9f\x98\x80\n";
    size_t used = 0;
    while (used < sizeof(expected) - 1u) {
        char bytes[4];
        assert(snag_term_input_wait(&host, SNAG_WAKE_INVALID, 0) & SNAG_TERM_WAIT_INPUT);
        ssize_t n = snag_term_input_read(&host, bytes, sizeof(bytes));
        if (n < 0 && errno == EAGAIN) continue;
        assert(n > 0 && (size_t)n <= sizeof(expected) - 1u - used);
        assert(!memcmp(bytes, expected + used, (size_t)n));
        used += (size_t)n;
        if (host.line_input) {
            DWORD flags;
            assert(GetHandleInformation(host.line_input, &flags) && !(flags & HANDLE_FLAG_INHERIT));
        }
    }
    assert(!host.line_input && !host.input_broker);
    assert(snag_term_input_restore(&host, true) == 0);
    assert(GetConsoleMode(input, &mode) && mode == host.input_mode);
    /* A following prompt must not receive a leftover CRLF as an empty line. */
    memset(&host, 0, sizeof(host));
    warm_input_broker(&host, isolated);
    keys[0].Event.KeyEvent.uChar.UnicodeChar = L'x';
    assert(WriteConsoleInputW(input, keys, 1u, &written) && written == 1u);
    assert(WriteConsoleInputW(input, keys + 3u, 1u, &written) && written == 1u);
    char bytes[4];
    assert(snag_term_input_read(&host, bytes, sizeof(bytes)) == 1 && bytes[0] == 'x');
    assert(snag_term_input_read(&host, bytes, sizeof(bytes)) < 0 && errno == EAGAIN);
    assert(snag_term_input_read(&host, bytes, sizeof(bytes)) == 1 && bytes[0] == '\n');
    assert(!host.input_broker);
    assert(FlushConsoleInputBuffer(input));
    struct snag_shutdown shutdown;
    atomic_store(&shutdown_signal_seen, 0);
    assert(snag_shutdown_install(&shutdown, test_shutdown_signal, false) == 0);
    assert(snag_term_input_capture(&host) == 0 && snag_term_input_hidden(&host) == 0);
    warm_input_broker(&host, isolated);
    HANDLE interrupter = (HANDLE)_beginthreadex(NULL, 0, interrupt_hidden_console, NULL, 0, NULL);
    assert(interrupter);
    uint64_t cancel_start = snag_monotonic_ms();
    ssize_t n = snag_term_input_read(&host, bytes, sizeof(bytes));
    uint64_t cancel_elapsed = snag_monotonic_ms() - cancel_start;
    assert(snag_term_input_restore(&host, true) == 0);
    assert(WaitForSingleObject(interrupter, 1000u) == WAIT_OBJECT_0 && CloseHandle(interrupter));
    snag_shutdown_detach(&shutdown);
    snag_shutdown_finish(&shutdown);
    assert(n <= 0 && atomic_load(&shutdown_signal_seen) == SIGINT && cancel_elapsed < 1000u);
    assert(!host.input_broker);
}

static void
test_classic_console(void)
{
    HANDLE original = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    assert(original != INVALID_HANDLE_VALUE);
    CONSOLE_SCREEN_BUFFER_INFO original_info;
    assert(GetConsoleScreenBufferInfo(original, &original_info));
    HANDLE screen = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CONSOLE_TEXTMODE_BUFFER, NULL);
    assert(screen != INVALID_HANDLE_VALUE);
    assert(SetConsoleScreenBufferSize(screen, original_info.dwSize));
    assert(SetConsoleWindowInfo(screen, TRUE, &original_info.srWindow));
    assert(SetConsoleActiveScreenBuffer(screen));
    DWORD original_mode;
    assert(GetConsoleMode(screen, &original_mode));
    assert(SetConsoleMode(screen, ENABLE_PROCESSED_OUTPUT));
    CONSOLE_SCREEN_BUFFER_INFO info;
    assert(GetConsoleScreenBufferInfo(screen, &info));
    WORD original_attributes = info.wAttributes;
    const WORD theme = FOREGROUND_GREEN | BACKGROUND_BLUE;
    assert(SetConsoleTextAttribute(screen, theme));
    int fd = _open_osfhandle((intptr_t)screen, _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    assert(fd >= 0);
    struct snag_term_host host = {0};
    host.output_console[0] = screen;
    host.output_mode[0] = original_mode;
    host.output_state[0] = (struct snag_console_state){
        .legacy = true, .initial_attributes = theme, .cursor = info.dwCursorPosition};
#define CLASSIC(text)                                                                              \
    assert(snag_term_output_write(&host, fd, text, sizeof(text) - 1u, false, NULL, NULL) == 0)
    CLASSIC("\033[2J\033[H\033[1;31");
    CLASSIC("mAB\033[0mC");
    CHAR_INFO cells[3];
    SMALL_RECT area = {0, info.srWindow.Top, 2, info.srWindow.Top};
    assert(ReadConsoleOutputW(screen, cells, (COORD){3, 1}, (COORD){0, 0}, &area));
    assert(cells[0].Char.UnicodeChar == L'A' && cells[1].Char.UnicodeChar == L'B' &&
           cells[2].Char.UnicodeChar == L'C');
    assert(cells[0].Attributes == (FOREGROUND_RED | FOREGROUND_INTENSITY | BACKGROUND_BLUE));
    assert(cells[2].Attributes == theme);
    CLASSIC("\033[2D\033[K");
    WCHAR row[4];
    DWORD got;
    assert(ReadConsoleOutputCharacterW(screen, row, 3u, (COORD){0, info.srWindow.Top}, &got) &&
           got == 3u);
    assert(row[0] == L'A' && row[1] == L' ' && row[2] == L' ');
    CLASSIC("\033[H");
    assert(GetConsoleScreenBufferInfo(screen, &info));
    size_t columns = (size_t)(info.srWindow.Right - info.srWindow.Left + 1);
    COORD before = info.dwCursorPosition;
    char *line = malloc(columns);
    assert(line);
    memset(line, 'x', columns);
    assert(snag_term_output_write(&host, fd, line, columns, false, NULL, NULL) == 0);
    free(line);
    assert(GetConsoleScreenBufferInfo(screen, &info));
    if (info.dwCursorPosition.X != info.srWindow.Right ||
        info.dwCursorPosition.Y != info.srWindow.Top || !host.output_state[0].pending_wrap) {
        (void)fprintf(stderr,
            "classic margin: columns=%zu before=%d,%d cursor=%d,%d viewport=%d,%d-%d,%d "
            "buffer=%d,%d pending=%u wrap=%d\n",
            columns, before.X, before.Y, info.dwCursorPosition.X, info.dwCursorPosition.Y,
            info.srWindow.Left, info.srWindow.Top, info.srWindow.Right, info.srWindow.Bottom,
            info.dwSize.X, info.dwSize.Y, (unsigned int)host.output_state[0].pending_wrap,
            host.output_state[0].wrap_column);
        WCHAR *written = malloc(columns * sizeof(*written));
        assert(
            written && ReadConsoleOutputCharacterW(screen, written, (DWORD)columns, before, &got));
        size_t prefix = 0;
        while (prefix < got && written[prefix] == L'x') ++prefix;
        (void)fprintf(
            stderr, "classic margin cells: got=%lu x-prefix=%zu\n", (unsigned long)got, prefix);
        free(written);
    }
    assert(info.dwCursorPosition.X == info.srWindow.Right &&
           info.dwCursorPosition.Y == info.srWindow.Top && host.output_state[0].pending_wrap);
    CLASSIC("\033[32mY");
    assert(GetConsoleScreenBufferInfo(screen, &info));
    assert(info.dwCursorPosition.X == 1 && info.dwCursorPosition.Y == info.srWindow.Top + 1);
    CLASSIC("\033[1A\r\033[2K");
    assert(ReadConsoleOutputCharacterW(screen, row, 3u, (COORD){0, info.srWindow.Top}, &got) &&
           got == 3u);
    assert(row[0] == L' ' && row[1] == L' ' && row[2] == L' ');
    CLASSIC("\033[?2004h\033[?2004l\033[H");
    assert(GetConsoleScreenBufferInfo(screen, &info) && info.dwCursorPosition.X == 0 &&
           info.dwCursorPosition.Y == info.srWindow.Top);
    CLASSIC("\033[91mR\033[22mB\033[31mN\033[1mI\033[0m");
    CHAR_INFO colors[4];
    area = (SMALL_RECT){0, info.srWindow.Top, 3, info.srWindow.Top};
    assert(ReadConsoleOutputW(screen, colors, (COORD){4, 1}, (COORD){0, 0}, &area));
    assert((colors[0].Attributes & FOREGROUND_INTENSITY) &&
           (colors[1].Attributes & FOREGROUND_INTENSITY) &&
           !(colors[2].Attributes & FOREGROUND_INTENSITY) &&
           (colors[3].Attributes & FOREGROUND_INTENSITY));
    CLASSIC("\033[H");
    line = malloc(columns);
    assert(line);
    memset(line, 'x', columns);
    assert(snag_term_output_write(&host, fd, line, columns, false, NULL, NULL) == 0 &&
           host.output_state[0].pending_wrap);
    SMALL_RECT narrow = info.srWindow;
    narrow.Right -= 5;
    assert(SetConsoleWindowInfo(screen, TRUE, &narrow));
    assert(SetConsoleScreenBufferSize(screen, (COORD){(SHORT)(columns - 5u), info.dwSize.Y}));
    assert(SetConsoleCursorPosition(screen, (COORD){2, info.srWindow.Top}));
    CLASSIC("Z");
    assert(!host.output_state[0].pending_wrap);
    assert(GetConsoleScreenBufferInfo(screen, &info) && info.dwCursorPosition.X == 3);
    assert(SetConsoleScreenBufferSize(screen, original_info.dwSize));
    assert(SetConsoleWindowInfo(screen, TRUE, &original_info.srWindow));
    assert(SetConsoleCursorPosition(screen, (COORD){0, (SHORT)(original_info.dwSize.Y - 1)}));
    assert(snag_term_output_write(&host, fd, line, columns, false, NULL, NULL) == 0 &&
           host.output_state[0].pending_wrap);
    CLASSIC("Y");
    assert(GetConsoleScreenBufferInfo(screen, &info));
    assert(info.dwCursorPosition.X == 1 && info.dwCursorPosition.Y == info.dwSize.Y - 1);
    assert(
        ReadConsoleOutputCharacterW(screen, row, 1u, (COORD){0, info.dwCursorPosition.Y}, &got) &&
        got == 1u && row[0] == L'Y');
    free(line);
    CLASSIC("\033[H\033[2K");
    CLASSIC("A\xe4\xb8\xadZ");
    assert(GetConsoleScreenBufferInfo(screen, &info) && info.dwCursorPosition.X == 4);
    snag_term_host_close(&host);
    assert(GetConsoleScreenBufferInfo(screen, &info) && info.wAttributes == theme);
    DWORD mode;
    assert(GetConsoleMode(screen, &mode) && mode == original_mode);
    assert(SetConsoleTextAttribute(screen, original_attributes));
    assert(SetConsoleActiveScreenBuffer(original) && CloseHandle(original));
    assert(close(fd) == 0);
#undef CLASSIC
}

static void
test_console_output(void)
{
    test_classic_console();
    wchar_t *malformed[] = {L"test", L"--snajpagent-private-writer", L"not-a-pipe"};
    assert(snag_output_broker_main(1, malformed) == -1);
    assert(snag_output_broker_main(2, malformed) == 125);
    assert(snag_output_broker_main(3, malformed) == 125);
    test_broker_parent_death(false, false, false);
    test_broker_parent_death(true, false, false);
    test_broker_parent_death(false, true, false);
#ifdef SNAG_LEGACY_PTY
    test_broker_parent_death(true, false, true);
#endif
    struct snag_term_host host = {0};
    int pair[2];
    assert(_pipe(pair, 4096u, _O_BINARY | _O_NOINHERIT) == 0);
    char output[65536];
    memset(output, 'x', sizeof(output));
    unsigned int calls = 0;
    uint64_t start = snag_monotonic_ms();
    assert(snag_term_output_write(
               &host, pair[1], output, sizeof(output), false, cancel_console_output, &calls) < 0 &&
           errno == ECANCELED);
    assert(calls == 2u && snag_monotonic_ms() - start < 2000u);
    assert(close(pair[1]) == 0);
    DWORD got;
    assert(ReadFile((HANDLE)_get_osfhandle(pair[0]), output, sizeof(output), &got, NULL) && got);
    for (DWORD i = 0; i < got; ++i) assert(output[i] == 'x');
    assert(close(pair[0]) == 0);
    int sink = _open("NUL", _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    assert(sink >= 0);
    assert(
        snag_term_output_write(&host, sink, "ok", 2u, false, cancel_console_output, &calls) == 0);
    assert(close(sink) == 0);
    snag_term_host_close(&host);
    assert(!host.writer);

    struct snag_output_broker *broker = NULL;
    sink = _open("NUL", _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    assert(sink >= 0);
    /* Warm startup separately so this cancellation probes a blocked write. */
    assert(snag_output_broker_write(&broker, sink, "warm", 4u, NULL, NULL) == 0 && broker);
    assert(_pipe(pair, 4096u, _O_BINARY | _O_NOINHERIT) == 0);
    memset(output, 'x', sizeof(output));
    calls = 0;
    start = snag_monotonic_ms();
    assert(snag_output_broker_write(
               &broker, pair[1], output, sizeof(output), cancel_console_output, &calls) < 0 &&
           errno == ECANCELED);
    assert(!broker && calls == 2u && snag_monotonic_ms() - start < 2000u);
    assert(close(pair[1]) == 0);
    assert(ReadFile((HANDLE)_get_osfhandle(pair[0]), output, sizeof(output), &got, NULL) && got);
    for (DWORD i = 0; i < got; ++i) assert(output[i] == 'x');
    assert(close(pair[0]) == 0);
    assert(snag_output_broker_write(&broker, sink, "fresh", 5u, NULL, NULL) == 0 && broker);
    assert(close(sink) == 0);
    snag_output_broker_close(broker);

    HANDLE screen = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CONSOLE_TEXTMODE_BUFFER, NULL);
    assert(screen != INVALID_HANDLE_VALUE);
    int fd = _open_osfhandle((intptr_t)screen, _O_WRONLY | _O_BINARY | _O_NOINHERIT);
    assert(fd >= 0);
    assert(snag_term_output_write(
               NULL, fd, "A\xe4\xb8\xad\xf0\x9f\x98\x80Z", 9u, false, NULL, NULL) == 0);
    WCHAR result[16] = {0};
    BOOL read_ok = ReadConsoleOutputCharacterW(screen, result, 10u, (COORD){0, 0}, &got);
    const WCHAR expected[] = {L'A', 0x4e2du, 0xd83du, 0xde00u, L'Z'};
    assert(SetConsoleCursorPosition(screen, (COORD){0, 1}));
    DWORD direct_count;
    assert(WriteConsoleW(screen, expected, 5u, &direct_count, NULL) && direct_count == 5u);
    WCHAR direct[16] = {0};
    assert(ReadConsoleOutputCharacterW(screen, direct, 10u, (COORD){0, 1}, &direct_count));
    /* Classic fonts/codepages can substitute non-ASCII glyphs even for direct
     * WriteConsoleW. Compare identical native screen projections. */
    if (!read_ok || got != direct_count || memcmp(result, direct, got * sizeof(*result))) {
        (void)fprintf(stderr,
            "console output ok=%u got=%lu error=%lu units:", (unsigned int)read_ok,
            (unsigned long)got, (unsigned long)GetLastError());
        for (DWORD i = 0; i < got; ++i) (void)fprintf(stderr, " %04x", (unsigned int)result[i]);
        (void)fprintf(stderr, "\n");
        (void)fprintf(stderr, "direct wide output got=%lu units:", (unsigned long)direct_count);
        for (DWORD i = 0; i < direct_count; ++i)
            (void)fprintf(stderr, " %04x", (unsigned int)direct[i]);
        (void)fprintf(stderr, "\n");
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(screen, &info))
            (void)fprintf(
                stderr, "console cursor %d,%d\n", info.dwCursorPosition.X, info.dwCursorPosition.Y);
        CHAR_INFO cells[10] = {0};
        SMALL_RECT rect = {0, 0, 9, 0};
        if (ReadConsoleOutputW(screen, cells, (COORD){10, 1}, (COORD){0, 0}, &rect)) {
            (void)fprintf(stderr, "console cells:");
            for (size_t i = 0; i < 10u; ++i)
                (void)fprintf(stderr, " %04x/%04x", (unsigned int)cells[i].Char.UnicodeChar,
                    (unsigned int)cells[i].Attributes);
            (void)fprintf(stderr, "\n");
        }
        abort();
    }
    assert(result[0] == L'A');
    broker = NULL;
    assert(SetConsoleCursorPosition(screen, (COORD){0, 2}));
    assert(snag_output_broker_write(
               &broker, fd, "A\xe4\xb8\xad\xf0\x9f\x98\x80Z", 9u, NULL, NULL) == 0);
    memset(result, 0, sizeof(result));
    assert(ReadConsoleOutputCharacterW(screen, result, 10u, (COORD){0, 2}, &got));
    assert(got == direct_count && !memcmp(result, direct, got * sizeof(*result)));
    snag_output_broker_close(broker);
    bool suffix = false;
    for (DWORD i = 0; i < got; ++i) suffix |= result[i] == L'Z';
    assert(suffix);
    assert(close(fd) == 0);
}

static void
test_console_keys(struct snag_term_host *host)
{
    static const struct {
        WORD key;
        WCHAR c;
        DWORD modifiers;
        WORD repeats;
        const char *bytes;
        size_t size;
    } cases[] = {{VK_ESCAPE, 0, 0, 1, "\033", 1}, {VK_ESCAPE, 27, 0, 1, "\033", 1},
        {VK_ESCAPE, 0, SHIFT_PRESSED, 2, "\033\033", 2}, {VK_UP, 0, 0, 1, "\033[A", 3},
        {VK_LEFT, 0, LEFT_CTRL_PRESSED, 1, "\033[1;5D", 6},
        {VK_HOME, 0, SHIFT_PRESSED | LEFT_ALT_PRESSED, 1, "\033[1;4H", 6},
        {VK_DELETE, 0, LEFT_ALT_PRESSED, 1, "\033[3;3~", 6},
        {VK_TAB, L'\t', SHIFT_PRESSED, 1, "\033[Z", 3},
        {'X', L'x', LEFT_ALT_PRESSED, 1, "\033x", 2},
        {'Q', L'@', RIGHT_ALT_PRESSED | LEFT_CTRL_PRESSED, 1, "@", 1},
        {VK_SPACE, 0, LEFT_CTRL_PRESSED, 1, "\0", 1}, {'C', 3, LEFT_CTRL_PRESSED, 1, "\003", 1},
        {'X', L'x', 0, 10, "xxxxxxxxxx", 10}, {VK_UP, 0, 0, 3, "\033[A\033[A\033[A", 9}};
    HANDLE input = (HANDLE)_get_osfhandle(0);
    DWORD written;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        INPUT_RECORD event = {.EventType = KEY_EVENT};
        event.Event.KeyEvent = (KEY_EVENT_RECORD){.bKeyDown = TRUE,
            .wRepeatCount = cases[i].repeats,
            .wVirtualKeyCode = cases[i].key,
            .uChar.UnicodeChar = cases[i].c,
            .dwControlKeyState = cases[i].modifiers};
        assert(WriteConsoleInputW(input, &event, 1u, &written) && written == 1u);
        size_t used = 0;
        while (used < cases[i].size) {
            char bytes[4];
            assert(snag_term_input_wait(host, SNAG_WAKE_INVALID, 0) & SNAG_TERM_WAIT_INPUT);
            ssize_t n = snag_term_input_read(host, bytes, sizeof(bytes));
            assert(n > 0 && (size_t)n <= cases[i].size - used);
            assert(!memcmp(bytes, cases[i].bytes + used, (size_t)n));
            used += (size_t)n;
        }
    }
    INPUT_RECORD events[20] = {0};
    for (size_t i = 0; i < 20u; ++i) {
        events[i].EventType = KEY_EVENT;
        events[i].Event.KeyEvent.bKeyDown = TRUE;
        events[i].Event.KeyEvent.wRepeatCount = 1;
        events[i].Event.KeyEvent.uChar.UnicodeChar = L'a';
    }
    assert(WriteConsoleInputW(input, events, 20u, &written) && written == 20u);
    for (size_t i = 0; i < 5u; ++i) {
        char bytes[4];
        assert(snag_term_input_wait(host, SNAG_WAKE_INVALID, 0) & SNAG_TERM_WAIT_INPUT);
        assert(snag_term_input_read(host, bytes, sizeof(bytes)) == 4);
        assert(!memcmp(bytes, "aaaa", 4u));
    }
    events[0].Event.KeyEvent.bKeyDown = FALSE;
    events[1].EventType = FOCUS_EVENT;
    events[2].EventType = WINDOW_BUFFER_SIZE_EVENT;
    events[2].Event.WindowBufferSizeEvent.dwSize = (COORD){80, 25};
    assert(WriteConsoleInputW(input, events, 3u, &written) && written == 3u);
    char bytes[4];
    assert(snag_term_input_read(host, bytes, sizeof(bytes)) < 0 && errno == EAGAIN);
    assert(snag_term_input_resized(host) && !snag_term_input_resized(host));
    assert(snag_term_input_wait(host, SNAG_WAKE_INVALID, 0) == 0);
}
#endif

#if defined(__linux__) && !defined(_WIN32)
static void
test_raw_pty_empty_read(void)
{
    int saved = dup(STDIN_FILENO);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(saved >= 0 && master >= 0);
    assert(grantpt(master) == 0 && unlockpt(master) == 0);
    const char *name = ptsname(master);
    assert(name);
    int slave = open(name, O_RDWR | O_NOCTTY);
    assert(slave >= 0 && dup2(slave, STDIN_FILENO) == STDIN_FILENO);
    struct snag_term_host host = {0};
    assert(snag_term_input_capture(&host) == 0 && snag_term_input_raw(&host, true) == 0);
    char received[8];
    assert(write(master, "x", 1u) == 1);
    assert(snag_term_input_native_wait(&host, SNAG_WAKE_INVALID, 1000) & SNAG_TERM_WAIT_INPUT);
    /* Raw VMIN=0 can return zero after readiness if input was flushed;
     * the live master can still deliver the emergency Ctrl-C chord. */
    assert(snag_term_input_flush(&host) == 0);
    assert(snag_term_input_native_read(&host, received, sizeof(received)) < 0 && errno == EAGAIN);
    assert(write(master, "\x03\x03\x03\x03\x03", 5u) == 5);
    assert(snag_term_input_native_wait(&host, SNAG_WAKE_INVALID, 1000) & SNAG_TERM_WAIT_INPUT);
    assert(snag_term_input_native_read(&host, received, sizeof(received)) == 5);
    assert(!memcmp(received, "\x03\x03\x03\x03\x03", 5u));
    assert(snag_term_input_restore(&host, true) == 0);
    assert(write(master, "\x04", 1u) == 1);
    assert(snag_term_input_native_wait(&host, SNAG_WAKE_INVALID, 1000) & SNAG_TERM_WAIT_INPUT);
    assert(snag_term_input_native_read(&host, received, sizeof(received)) == 0);
    assert(close(master) == 0);
    assert(snag_term_input_native_wait(&host, SNAG_WAKE_INVALID, 1000) & SNAG_TERM_WAIT_END);
    int pipefd[2];
    assert(pipe(pipefd) == 0 && close(pipefd[1]) == 0);
    assert(dup2(pipefd[0], STDIN_FILENO) == STDIN_FILENO);
    assert(snag_term_input_native_wait(&host, SNAG_WAKE_INVALID, 1000) & SNAG_TERM_WAIT_END);
    assert(snag_term_input_native_read(&host, received, sizeof(received)) == 0);
    assert(dup2(saved, STDIN_FILENO) == STDIN_FILENO);
    assert(close(saved) == 0 && close(slave) == 0 && close(pipefd[0]) == 0);
}
#endif

static atomic_uint console_interrupts;
static void
test_control_signal(int number)
{
    if (number == SIGINT) (void)atomic_fetch_add(&console_interrupts, 1u);
}

#ifdef _WIN32
static void
test_pipe_input_wait(void)
{
    int pipe[2];
    int saved = _dup(STDIN_FILENO);
    assert(saved >= 0 && _pipe(pipe, 4096, _O_BINARY) == 0);
    assert(_dup2(pipe[0], STDIN_FILENO) == 0 && _close(pipe[0]) == 0);
    struct snag_term_host host = {0};
    assert(snag_term_input_wait(&host, SNAG_WAKE_INVALID, 0) == 0);
    uint64_t start = snag_monotonic_ms();
    assert(snag_term_input_wait(&host, SNAG_WAKE_INVALID, 30) == 0);
    assert(snag_monotonic_ms() - start >= 30u);
    snag_wake_fd wake[2];
    assert(snag_wakeup_create(wake) == 0);
    snag_wakeup_send(wake[1]);
    assert(snag_term_input_wait(&host, wake[0], -1) == SNAG_TERM_WAIT_WAKE);
    snag_wakeup_drain(wake[0]);
    assert(_write(pipe[1], "x", 1u) == 1);
    assert(snag_term_input_wait(&host, wake[0], -1) == SNAG_TERM_WAIT_INPUT);
    char data[4];
    assert(snag_term_input_read(&host, data, sizeof(data)) == 1 && data[0] == 'x');
    assert(snag_term_input_wait(&host, wake[0], 0) == 0);
    assert(_close(pipe[1]) == 0);
    assert(snag_term_input_wait(&host, wake[0], -1) == SNAG_TERM_WAIT_INPUT);
    assert(snag_term_input_read(&host, data, sizeof(data)) == 0);
    snag_wakeup_close(wake);
    assert(_dup2(saved, STDIN_FILENO) == 0 && _close(saved) == 0);
}
#endif

static void
test_input_mode(void)
{
    assert(snag_isatty(-1) == 0 && errno == EBADF);
#ifdef _WIN32
    int sink = _open("NUL", _O_WRONLY | _O_BINARY);
    assert(sink >= 0 && !snag_isatty(sink) && close(sink) == 0);
#endif
#ifndef _WIN32
    struct snag_term_host invalid_output = {0};
    assert(snag_term_output_open(&invalid_output, -1) == -1 && errno == EBADF);
    assert(snag_term_reopen(-1, O_RDWR) == -1 && errno == EBADF);
    assert(snag_term_reopen(-1, O_RDWR | O_CREAT) == -1 && errno == EINVAL);
    int nonterminal = open("/dev/null", O_WRONLY);
    assert(nonterminal >= 0);
    errno = 0;
    assert(snag_term_output_open(&invalid_output, nonterminal) == -1 && errno == ENOTTY);
    errno = EIO;
    assert(snag_term_output_open(&invalid_output, nonterminal) == -1 && errno == ENOTTY);
    assert(close(nonterminal) == 0);
    /* Reopening must leave the inherited terminal's status flags untouched,
     * including on the old BSD paths without ttyname_r. */
    int master, slave;
    assert(openpty(&master, &slave, NULL, NULL, NULL) == 0);
    int inherited = fcntl(slave, F_GETFL);
    assert(inherited >= 0 && !(inherited & O_NONBLOCK));
    const int access[] = {O_RDONLY, O_WRONLY, O_RDWR};
    for (size_t i = 0u; i < sizeof(access) / sizeof(access[0]); ++i) {
        int reopened = snag_term_reopen(slave, access[i]);
        assert(reopened >= 0);
        struct stat before, after;
        assert(fstat(slave, &before) == 0 && fstat(reopened, &after) == 0);
        assert(before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
               before.st_rdev == after.st_rdev);
        int flags = fcntl(reopened, F_GETFL);
        assert(flags >= 0 && (flags & O_ACCMODE) == access[i] && (flags & O_NONBLOCK));
        assert(fcntl(reopened, F_GETFD) & FD_CLOEXEC);
        assert(close(reopened) == 0 && fcntl(slave, F_GETFL) == inherited);
    }
    assert(close(slave) == 0 && close(master) == 0);
#endif
    if (snag_isatty(2)) {
        struct snag_term_host output_host = {0};
#ifdef _WIN32
        DWORD original_mode, changed_mode;
        assert(GetConsoleMode((HANDLE)_get_osfhandle(2), &original_mode));
#endif
        int copy = snag_term_output_open(&output_host, 2);
        assert(copy >= 0 && snag_isatty(copy));
#ifdef _WIN32
        DWORD flags;
        assert(GetConsoleMode((HANDLE)_get_osfhandle(copy), &changed_mode));
        assert(
            output_host.output_state[1].legacy
                ? !(changed_mode & (ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_WRAP_AT_EOL_OUTPUT))
                : (changed_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0);
        assert(snag_term_output_mode(&output_host, false) == 0);
        assert(GetConsoleMode((HANDLE)_get_osfhandle(copy), &changed_mode) &&
               changed_mode == original_mode);
        assert(snag_term_output_mode(&output_host, true) == 0);
        assert(GetConsoleMode((HANDLE)_get_osfhandle(copy), &changed_mode));
        assert(
            output_host.output_state[1].legacy
                ? !(changed_mode & (ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_WRAP_AT_EOL_OUTPUT))
                : (changed_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0);
        assert(GetHandleInformation((HANDLE)_get_osfhandle(copy), &flags) &&
               !(flags & HANDLE_FLAG_INHERIT));
#else
        int flags = fcntl(copy, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC) != 0);
        snag_file_info original, reopened;
        assert(snag_fstat(2, &original) == 0 && snag_fstat(copy, &reopened) == 0);
        assert(S_ISCHR(reopened.st_mode) && original.st_rdev == reopened.st_rdev);
#endif
        snag_term_host_close(&output_host);
#ifdef _WIN32
        assert(GetConsoleMode((HANDLE)_get_osfhandle(2), &changed_mode) &&
               changed_mode == original_mode);
#endif
        assert(close(copy) == 0 && snag_isatty(2));
    }
    if (!snag_isatty(0)) return;
#ifdef _WIN32
    test_native_editor();
    test_hidden_console(false);
    test_hidden_console(true);
    test_console_output();
    test_standard_console_creation();
#endif
    struct snag_term_host host = {0};
#ifdef _WIN32
    UINT codepage = GetConsoleCP();
#endif
    assert(snag_term_input_capture(&host) == 0);
    assert(snag_term_input_raw(&host, true) == 0);
#ifdef _WIN32
    DWORD mode;
    assert(GetConsoleMode((HANDLE)_get_osfhandle(0), &mode));
    assert(!(mode & (ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT)));
    assert(GetConsoleCP() == codepage);
#else
    struct termios raw;
    assert(tcgetattr(0, &raw) == 0 && !(raw.c_lflag & (ECHO | ICANON | ISIG)));
#endif
    assert(snag_term_input_flush(&host) == 0);
    assert(snag_term_controls_install(&host, test_control_signal, test_control_signal) == 0);
#ifdef _WIN32
    assert(GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, GetCurrentProcessId()));
    uint64_t deadline = snag_monotonic_ms() + 1000u;
    while (!atomic_load(&console_interrupts) && snag_monotonic_ms() < deadline)
        assert(snag_sleep_ms(1u) == 0);
    assert(atomic_load(&console_interrupts) == 1u);
    assert(snag_term_input_wait(&host, SNAG_WAKE_INVALID, 1000) == SNAG_TERM_WAIT_WAKE);
    char ignored[4];
    assert(snag_term_input_read(&host, ignored, sizeof(ignored)) < 0 && errno == EAGAIN);
#else
    assert(raise(SIGINT) == 0);
    uint64_t deadline = snag_monotonic_ms() + 1000u;
    /* Old libc_r defers process-directed raise until its scheduler runs. */
    while (!atomic_load(&console_interrupts) && snag_monotonic_ms() < deadline)
        (void)snag_sleep_ms(1u);
    assert(atomic_load(&console_interrupts) == 1u);
#endif
    snag_term_controls_restore(&host);
#ifndef _WIN32
    struct sigaction restored_control;
    assert(sigaction(SIGINT, NULL, &restored_control) == 0 &&
           restored_control.sa_handler == host.sigint.sa_handler);
#endif
    assert(snag_term_input_wait(&host, SNAG_WAKE_INVALID, -2) < 0 && errno == EINVAL);
    snag_wake_fd wake[2];
    assert(snag_wakeup_create(wake) == 0);
    snag_wakeup_send(wake[1]);
    assert(snag_term_input_wait(&host, wake[0], 1000) == SNAG_TERM_WAIT_WAKE);
    /* Readiness observation must neither consume bytes nor lose registration. */
    assert(snag_term_input_wait(&host, wake[0], 1000) == SNAG_TERM_WAIT_WAKE);
    snag_wakeup_drain(wake[0]);
    assert(snag_term_input_wait(&host, wake[0], 0) == 0);
    snag_wakeup_send(wake[1]);
    assert(snag_term_input_wait(&host, wake[0], 1000) == SNAG_TERM_WAIT_WAKE);
    snag_wakeup_drain(wake[0]);
    snag_wakeup_close(wake);
#ifdef _WIN32
    INPUT_RECORD keys[3] = {0};
    const WCHAR characters[] = {0x4e2du, 0xd83du, 0xde00u};
    const char expected[] = "\xe4\xb8\xad\xf0\x9f\x98\x80";
    char received[sizeof(expected) - 1u];
    DWORD written;
    HANDLE input = (HANDLE)_get_osfhandle(0);
    for (size_t i = 0; i < 3u; ++i) {
        keys[i].EventType = KEY_EVENT;
        keys[i].Event.KeyEvent.bKeyDown = TRUE;
        keys[i].Event.KeyEvent.wRepeatCount = 1;
        keys[i].Event.KeyEvent.uChar.UnicodeChar = characters[i];
    }
    assert(WriteConsoleInputW(input, keys, 3u, &written) && written == 3u);
    size_t used = 0;
    while (used < sizeof(received)) {
        int ready = snag_term_input_wait(&host, SNAG_WAKE_INVALID, 1000);
        if (ready < 0 || !(ready & SNAG_TERM_WAIT_INPUT)) {
            DWORD available = 0;
            (void)GetNumberOfConsoleInputEvents(input, &available);
            (void)fprintf(stderr,
                "console ready=%d used=%zu queued=%lu cache=%u/%u key=%u/%u repeat=%u\n", ready,
                used, (unsigned long)available, host.input_next, host.input_count,
                host.input_key_at, host.input_key_len, host.input_repeats);
            (void)snag_term_input_restore(&host, true);
            abort();
        }
        ssize_t got = snag_term_input_read(&host, received + used, sizeof(received) - used);
        if (got < 0 && errno == EAGAIN) continue;
        assert(got > 0);
        used += (size_t)got;
    }
    if (memcmp(received, expected, sizeof(received))) {
        (void)fprintf(stderr, "console input bytes:");
        for (size_t i = 0; i < sizeof(received); ++i)
            (void)fprintf(stderr, " %02x", (unsigned char)received[i]);
        (void)fprintf(stderr, "\n");
        assert(snag_term_input_restore(&host, true) == 0);
        abort();
    }
    assert(WriteConsoleInputW(input, keys + 1u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) < 0 && errno == EAGAIN);
    assert(WriteConsoleInputW(input, keys + 2u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) == 4);
    assert(!memcmp(received, expected + 3u, 4u));
    assert(WriteConsoleInputW(input, keys + 1u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) < 0 && errno == EAGAIN);
    assert(snag_term_input_flush(&host) == 0 && host.input_high == 0);
    /* Malformed UTF-16 must not lose subsequent text or end the session. */
    assert(WriteConsoleInputW(input, keys + 2u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) == 3);
    assert(!memcmp(received, "\xef\xbf\xbd", 3u));
    assert(WriteConsoleInputW(input, keys + 1u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) < 0 && errno == EAGAIN);
    assert(WriteConsoleInputW(input, keys + 1u, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) == 3 && host.input_high);
    assert(!memcmp(received, "\xef\xbf\xbd", 3u));
    keys[0].Event.KeyEvent.uChar.UnicodeChar = L'x';
    assert(WriteConsoleInputW(input, keys, 1u, &written) && written == 1u);
    assert(snag_term_input_read(&host, received, sizeof(received)) == 4 && !host.input_high);
    assert(!memcmp(received, "\xef\xbf\xbdx", 4u));
    test_console_keys(&host);
#endif
    assert(snag_term_input_restore(&host, false) == 0);
#ifdef _WIN32
    assert(GetConsoleMode((HANDLE)_get_osfhandle(0), &mode) && mode == host.input_mode);
    assert(GetConsoleCP() == codepage);
#else
    struct termios restored;
    assert(tcgetattr(0, &restored) == 0);
    tcflag_t transient = 0;
#ifdef PENDIN
    /* BSD sets this when restoring canonical mode without flushing input. */
    transient = PENDIN;
#endif
    assert(((restored.c_lflag ^ host.input_mode.c_lflag) & ~transient) == 0 &&
           restored.c_iflag == host.input_mode.c_iflag);
#endif
    assert(snag_term_input_raw(&host, true) == 0 && snag_term_input_restore(&host, true) == 0);
    if (snag_isatty(2))
        assert(snag_term_host_columns() > 0u);
    else
        assert(snag_term_host_columns() == 0u);
}

#ifndef _WIN32
static void
test_posix_child_ownership(void)
{
    char **env = snag_environment_entries();
    char *directory = snag_realpath(".");
    char *shell = snag_default_shell();
    struct snag_child waiting, exited;
    snag_child_init(&waiting);
    snag_child_init(&exited);
    assert(env && directory && shell);
    assert(snag_child_spawn(&waiting, shell, "read value; exit 7", directory, env, false) == 0);
    assert(snag_child_spawn(&exited, shell, "exit 9", directory, env, false) == 0);
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    int done;
    while ((done = snag_child_exited(&exited)) == 0) {
        assert(snag_monotonic_ms() < deadline);
        assert(snag_sleep_ms(1u) == 0);
    }
    assert(done == 1 && !exited.reaped);
    assert(snag_child_exited(&waiting) == 0 && !waiting.reaped);
    for (unsigned i = 0; i < 3; ++i) assert(snag_child_exited(&exited) == 1 && !exited.reaped);
    assert(snag_child_reap(&exited) == 0 && exited.exit_code == 9);
    assert(snag_child_exited(&waiting) == 0 && !waiting.reaped);
    snag_child_free(&exited);
    snag_child_free(&waiting);
    struct snag_child unowned;
    snag_child_init(&unowned);
    unowned.pid = getpid();
    assert(snag_child_exited(&unowned) == -1 && errno == ECHILD && unowned.reaped);
    snag_environment_entries_free(env);
    free(directory);
    free(shell);
}

static void
test_posix_process(bool pty)
{
    char **env = snag_environment_entries();
    char *directory = snag_realpath(".");
    char *shell = snag_default_shell();
    struct snag_child child;
    snag_child_init(&child);
    assert(env && directory && shell);
    const char *command = pty ? "test -t 1 && printf native-pty; exit 7"
                              : "read value; printf native-out; printf native-err >&2; exit 7";
    assert(snag_child_spawn(&child, shell, command, directory, env, pty) == 0);
    if (!pty) {
        assert(snag_child_exited(&child) == 0 && !child.reaped);
        assert(snag_child_write(&child, "ready\n", 6u) == 6);
        snag_child_close_stream(&child, 2u);
    }
    char output[2][128] = {{0}};
    size_t used[2] = {0};
    bool open[2] = {true, !pty};
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    while (open[0] || open[1]) {
        assert(snag_monotonic_ms() < deadline);
        struct snag_child_event events[2];
        size_t count = 0;
        for (unsigned int i = 0; i < 2u; ++i)
            if (open[i]) events[count++] = (struct snag_child_event){&child, i, SNAG_CHILD_READ, 0};
        assert(snag_child_wait(events, count, SNAG_WAKE_INVALID, 20) >= 0);
        for (size_t i = 0; i < count; ++i) {
            unsigned int stream = events[i].stream;
            if (!events[i].revents) continue;
            ssize_t n = snag_child_read(&child, stream, output[stream] + used[stream],
                sizeof(output[stream]) - used[stream] - 1u);
            assert(n >= 0 || errno == EAGAIN || errno == EINTR);
            if (n > 0) {
                used[stream] += (size_t)n;
            } else if (!n) {
                open[stream] = false;
                snag_child_close_stream(&child, stream);
            }
        }
    }
    int exited;
    while ((exited = snag_child_exited(&child)) == 0) {
        assert(snag_monotonic_ms() < deadline);
        assert(snag_sleep_ms(1u) == 0);
    }
    if (exited != 1 || child.reaped)
        fprintf(stderr, "process exit poll: pty=%d pid=%ld rc=%d errno=%d reaped=%d\n", pty,
            (long)child.pid, exited, errno, child.reaped);
    assert(exited == 1 && !child.reaped);
    assert(snag_child_exited(&child) == 1 && !child.reaped);
    assert(!strcmp(output[0], pty ? "native-pty" : "native-out"));
    assert(!strcmp(output[1], pty ? "" : "native-err"));
    assert(snag_child_reap(&child) == 0 && child.reaped && child.exit_code == 7);
    snag_child_free(&child);
    snag_environment_entries_free(env);
    free(directory);
    free(shell);
}
#endif

static void
test_platform(void)
{
#ifdef _WIN32
    test_cmd_argument_probe();
    test_direct_argv_limits();
    test_native_process(false, false);
    test_native_process(true, false);
    test_native_process_input(false, false);
    test_native_process_input(true, false);
    test_native_process_input(false, true);
#ifdef SNAG_LEGACY_PTY
    test_native_process(true, true);
    test_native_process_input(true, true);
    test_legacy_collector_failure();
    test_legacy_console_interrupt();
    test_native_process_descendant(true, true);
#endif
    test_native_process_fanout();
    test_native_process_descendant(false, false);
    test_native_process_descendant(true, false);
    test_home_environment();
#else
    test_posix_child_ownership();
    test_posix_process(false);
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) ||    \
    defined(__NetBSD__)
    test_posix_process(true);
#endif
#endif
    assert(!snag_environment(NULL) && errno == EINVAL);
    char *shell = snag_default_shell();
    assert(shell && snag_file_executable(shell) == 0);
    char *program = snag_program_path(shell);
    assert(program && snag_file_executable(program) == 0 && snag_path_root_len(program));
    free(program);
    free(shell);
    char hostname[1024];
    assert(snag_hostname(hostname, sizeof(hostname)) == 0 && hostname[0]);
    assert(snag_utf8_valid((unsigned char *)hostname, strlen(hostname), true));
    struct snag_shutdown shutdown;
#ifndef _WIN32
    struct sigaction before_shutdown, after_shutdown;
    assert(sigaction(SIGTERM, NULL, &before_shutdown) == 0);
#endif
    assert(snag_shutdown_install(&shutdown, test_shutdown_signal, true) == 0);
    assert(raise(SIGTERM) == 0 && atomic_load(&shutdown_signal_seen) == SIGTERM);
#ifndef _WIN32
    assert(raise(SIGHUP) == 0 && atomic_load(&shutdown_signal_seen) == SIGHUP);
#endif
    snag_shutdown_detach(&shutdown);
    snag_shutdown_finish(&shutdown);
#ifndef _WIN32
    assert(sigaction(SIGTERM, NULL, &after_shutdown) == 0 &&
           before_shutdown.sa_handler == after_shutdown.sa_handler);
#endif
    struct snag_signal_mask saved;
    assert(snag_term_signals_block(&saved) == 0);
#ifndef _WIN32
    sigset_t current, sample;
    assert(sigemptyset(&sample) == 0 && !sigismember(&sample, SIGINT));
    assert(sigaddset(&sample, SIGINT) == 0 && sigismember(&sample, SIGINT));
    assert(!sigismember(&sample, SIGTERM));
    assert(sigdelset(&sample, SIGINT) == 0 && !sigismember(&sample, SIGINT));
    assert(pthread_sigmask(SIG_SETMASK, NULL, &current) == 0);
    assert(sigismember(&current, SIGINT) && sigismember(&current, SIGWINCH));
#endif
    assert(snag_term_signals_unblock() == 0);
    assert(snag_term_signals_restore(&saved) == 0);
#ifndef _WIN32
    assert(pthread_sigmask(SIG_SETMASK, NULL, &current) == 0);
    assert(sigismember(&current, SIGINT) == sigismember(&saved.native, SIGINT));
    assert(sigismember(&current, SIGWINCH) == sigismember(&saved.native, SIGWINCH));
#endif
    unsigned char random[32], again[32];
    uint64_t before = snag_monotonic_ms();
    uint64_t wall = snag_time_ms();
    time_t seconds = time(NULL);
    FILE *file = test_tmpfile();
    char content[4] = {0};
    int fd;

    assert(snag_sleep_ms(0u) == 0);
    uint64_t next = snag_monotonic_ms();
    assert(next >= before);
    before = next;
    assert(snag_sleep_ms(20u) == 0 && snag_monotonic_ms() >= before + 1u);
#ifdef __APPLE__
    struct timespec uptime;
    assert(clock_gettime(CLOCK_UPTIME_RAW, &uptime) == 0 && uptime.tv_sec >= 0);
    uint64_t uptime_ms = (uint64_t)uptime.tv_sec * 1000u +
                         (uint64_t)uptime.tv_nsec / 1000000u;
    uint64_t session = snag_session_clock_ms();
    uint64_t difference = session >= uptime_ms ? session - uptime_ms : uptime_ms - session;
    assert(difference < 1000u);
#endif
#ifdef SNAJPAGENT_LEGACY_LINUX_CLOCK
    int __real_clock_gettime(clockid_t clock, struct timespec * out);
    struct timespec invalid_clock;
    errno = 0;
    assert(__real_clock_gettime((clockid_t)123456, &invalid_clock) == -1);
    int invalid_clock_error = errno;
    assert(clock_gettime((clockid_t)123456, &invalid_clock) == -1 && errno == invalid_clock_error);
#endif
    assert(snag_sleep_ms(UINT_MAX) == -1 && errno == EINVAL);
    assert(snag_text_locale_init());

    /* libc time() can use a coarse vDSO value just behind a second boundary. */
    assert(seconds > 0 && wall / 1000u <= (uint64_t)seconds + 1u);
    assert(wall / 1000u + 1u >= (uint64_t)seconds);
    assert(snag_random_bytes(NULL, 0u) == 0);
    assert(snag_random_bytes(random, sizeof(random)) == 0);
    assert(snag_random_bytes(again, sizeof(again)) == 0);
    assert(memcmp(random, again, sizeof(random)) != 0);
    assert(snag_monotonic_ms() >= before);
    assert(snag_char_width('A') == 1);
    assert(snag_char_width('\n') == -1);
    assert(snag_char_width(0u) == 0);
    assert(snag_char_width(0xd800u) == -1);
    assert(snag_char_width(0xdfffu) == -1);
    assert(snag_char_width(0x110000u) == -1);
#if defined(_WIN32) || defined(SNAJPAGENT_STATIC_UTF8) || defined(__ANDROID__)
    assert(snag_char_width(0x0301u) == 0);
    assert(snag_char_width(0x4e2du) == 2);
    assert(snag_char_width(0x1f600u) == 2);
#endif
    assert(file);
    fd = fileno(file);
    assert(snag_fd_cloexec(fd) == 0);
    int copy = snag_dup_read(fd);
    assert(copy >= 0);
#ifdef _WIN32
    DWORD inherited;
    assert(GetHandleInformation((HANDLE)_get_osfhandle(copy), &inherited) &&
           !(inherited & HANDLE_FLAG_INHERIT));
#else
    int copy_flags = fcntl(copy, F_GETFD);
    assert(copy_flags >= 0 && (copy_flags & FD_CLOEXEC) != 0);
#endif
    assert(close(copy) == 0);
    assert(snag_dup_read(-1) < 0 && errno == EBADF);
    {
        time_t seconds = 1709164800; /* 2024-02-29, UTC. */
        struct tm utc, local;
        assert(snag_gmtime(&seconds, &utc) == &utc && utc.tm_year == 124 && utc.tm_mon == 1 &&
               utc.tm_mday == 29 && utc.tm_hour == 0);
        assert(snag_localtime(&seconds, &local) == &local && mktime(&local) == seconds);
    }
#ifdef _WIN32
    DWORD flags;
    assert(GetHandleInformation((HANDLE)_get_osfhandle(fd), &flags));
    assert(!(flags & HANDLE_FLAG_INHERIT));
#else
    int flags = fcntl(fd, F_GETFD);
    assert(flags >= 0 && (flags & FD_CLOEXEC) != 0);
#endif
    assert(snag_write_full(fd, NULL, 0u) == 0);
    assert(snag_write_full(fd, "abc", 3u) == 0);
    assert(snag_sync_file(fd) == 0);
    assert(snag_fsync(fd) == 0);
    struct snag_file_privacy privacy;
#ifndef _WIN32
    /* tmpfile's initial permissions vary across libc implementations. */
    assert(fchmod(fd, 0600) == 0);
    assert(snag_fd_privacy(fd, &privacy) == 0);
    assert(privacy.effective_owner && privacy.private_access);
    assert(privacy.real_owner == (getuid() == geteuid()));
    assert(fchmod(fd, 0644) == 0);
    assert(snag_fd_privacy(fd, &privacy) == 0 && !privacy.private_access);
    assert(fchmod(fd, 0600) == 0);
#endif
    rewind(file);
    assert(fread(content, 1u, 3u, file) == 3u);
    assert(strcmp(content, "abc") == 0);
    assert(fclose(file) == 0);
    errno = 0;
    assert(snag_fd_cloexec(-1) == -1 && errno == EBADF);
    errno = 0;
    assert(snag_write_full(-1, "x", 1u) == -1 && errno == EBADF);
    errno = 0;
    assert(snag_sync_file(-1) == -1 && errno == EBADF);
    errno = 0;
    assert(snag_sync_dir(-1) == -1 && errno == EBADF);
    errno = 0;
    assert(snag_fd_privacy(-1, &privacy) == -1 && errno == EBADF);
    errno = 0;
    assert(snag_fd_privacy(-1, NULL) == -1 && errno == EINVAL);
}

#ifndef _WIN32
static void *
thread_wakeup_worker(void *opaque)
{
    snag_wake_fd *pair = opaque;
    assert(snag_wakeup_wait(pair[0], 1000) == 1);
    snag_wakeup_drain(pair[0]);
    return opaque;
}
#endif

static void
test_wakeup(void)
{
    snag_wake_fd pair[2];
    assert(snag_wakeup_create(pair) == 0);
    for (size_t i = 0; i < 2u; ++i) {
#ifdef _WIN32
        DWORD flags;
        assert(GetHandleInformation((HANDLE)pair[i], &flags) && !(flags & HANDLE_FLAG_INHERIT));
#else
        int flags = fcntl(pair[i], F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC) != 0);
#endif
    }
    assert(snag_wakeup_wait(pair[0], 0) == 0);
    snag_wakeup_send(pair[1]);
    snag_wakeup_send(pair[1]);
    assert(snag_wakeup_wait(pair[0], 1000) == 1);
    snag_wakeup_drain(pair[0]);
    assert(snag_wakeup_wait(pair[0], 1) == 0);
    snag_wakeup_send(pair[1]);
    assert(snag_wakeup_wait(pair[0], -1) == 1);
    snag_wakeup_drain(pair[0]);
#ifndef _WIN32
    for (unsigned int i = 0u; i < 4u; ++i) {
        pthread_t thread;
        void *result = NULL;
        assert(pthread_create(&thread, NULL, thread_wakeup_worker, pair) == 0);
        snag_wakeup_send(pair[1]);
        assert(pthread_join(thread, &result) == 0 && result == pair);
        assert(snag_wakeup_wait(pair[0], 0) == 0);
    }
#endif
    snag_wakeup_close(pair);
    assert(pair[0] == SNAG_WAKE_INVALID && pair[1] == SNAG_WAKE_INVALID);
    snag_wakeup_close(pair);
    assert(snag_wakeup_wait(SNAG_WAKE_INVALID, 0) == 0);
    assert(snag_wakeup_wait(SNAG_WAKE_INVALID, -1) == -1 && errno == EINVAL);
}

static void
test_session_transport(void)
{
    assert(SNAG_SESSION_BOUND == 14 && SNAG_SESSION_OFFER == 15 && SNAG_SESSION_PROGRESS == 16 &&
           SNAG_SESSION_RELEASE == 17 && SNAG_SESSION_RELEASED == 18 && SNAG_SESSION_STATUS == 19);
    struct snag_session_packet sent = {0}, received = {0};
    assert(snag_session_packet_set(&sent, SNAG_SESSION_OUTPUT, "hello", 5u) == 0);
    assert(snag_session_packet_length(&sent) == 5u);
    assert(snag_session_packet_type(&sent) == SNAG_SESSION_OUTPUT);
    assert(snag_session_packet_set(&sent, 0, NULL, 0u) < 0 && errno == EINVAL);
    assert(snag_session_packet_set(&sent, SNAG_SESSION_INPUT, NULL, 1u) < 0 && errno == EINVAL);
    assert(
        snag_session_packet_set(&sent, SNAG_SESSION_INPUT, "x", SNAG_SESSION_FRAME_MAX + 1u) < 0);
#ifndef _WIN32
    if (!snag_session_host_supported()) return;
    assert(snag_session_peer_verify(-1) < 0 && errno == EBADF);
    int pair[2];
    assert(snag_session_stream_pair(pair) == 0);
    int verified = snag_session_peer_verify(pair[1]);
    assert(verified == 0 || verified == 1);
    assert(fcntl(pair[0], F_GETFL) & O_NONBLOCK);
    assert(fcntl(pair[1], F_GETFD) & FD_CLOEXEC);
    assert(snag_session_packet_read(pair[1], &received) == 0);
    /* Split every header and payload boundary; a short read is never EOF or
     * a complete user input. Each frame consumes only its own bytes. */
    for (size_t split = 1u; split < sent.used; ++split) {
        received = (struct snag_session_packet){0};
        assert(write(pair[0], sent.bytes, split) == (ssize_t)split);
        if (split == 1u) {
            assert(snag_session_peer_verify(pair[1]) == 1);
            assert(snag_session_peer_verify(pair[1]) == 1);
        }
        assert(snag_session_packet_read(pair[1], &received) == 0);
        assert(
            write(pair[0], sent.bytes + split, sent.used - split) == (ssize_t)(sent.used - split));
        assert(snag_session_packet_read(pair[1], &received) == 1);
        assert(received.used == sent.used && !memcmp(received.bytes, sent.bytes, sent.used));
    }
    assert(snag_session_packet_write(pair[0], &sent) == 1);
    assert(snag_session_packet_set(&sent, SNAG_SESSION_DETACH, NULL, 0u) == 0);
    assert(snag_session_packet_write(pair[0], &sent) == 1);
    received = (struct snag_session_packet){0};
    assert(snag_session_packet_read(pair[1], &received) == 1);
    assert(snag_session_packet_type(&received) == SNAG_SESSION_OUTPUT);
    received = (struct snag_session_packet){0};
    assert(snag_session_packet_read(pair[1], &received) == 1);
    assert(snag_session_packet_type(&received) == SNAG_SESSION_DETACH);
    /* Legacy status support must not admit old attachment/input frames. */
    for (unsigned char version = 2u; version <= 4u; ++version) {
        struct snag_session_packet legacy = sent;
        legacy.bytes[2] = version;
        assert(write(pair[0], legacy.bytes, legacy.used) == (ssize_t)legacy.used);
        received = (struct snag_session_packet){0};
        assert(snag_session_packet_read(pair[1], &received) < 0 && errno == EPROTO);
    }
    for (size_t bad = 0u; bad < SNAG_SESSION_HEADER; ++bad) {
        struct snag_session_packet corrupt = sent;
        corrupt.bytes[bad] = 255u;
        if (bad == 4u || bad == 5u) continue;
        assert(write(pair[0], corrupt.bytes, SNAG_SESSION_HEADER) == SNAG_SESSION_HEADER);
        received = (struct snag_session_packet){0};
        assert(snag_session_packet_read(pair[1], &received) < 0 && errno == EPROTO);
    }
    int small = 1024;
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    unsigned char payload[SNAG_SESSION_FRAME_MAX];
    memset(payload, 0xa5, sizeof(payload));
    assert(snag_session_packet_set(&sent, SNAG_SESSION_OUTPUT, payload, sizeof(payload)) == 0);
    assert(snag_session_packet_write(pair[0], &sent) == 0);
    assert(sent.offset > 0u && sent.offset < sent.used);
    received = (struct snag_session_packet){0};
    for (unsigned int attempts = 0u; received.used != sent.used; ++attempts) {
        assert(attempts < 100u);
        assert(snag_session_packet_read(pair[1], &received) >= 0);
        assert(snag_session_packet_write(pair[0], &sent) >= 0);
    }
    assert(!memcmp(sent.bytes, received.bytes, sent.used));
    assert(close(pair[0]) == 0);
    received = (struct snag_session_packet){0};
    assert(snag_session_packet_read(pair[1], &received) < 0 && errno == ECONNRESET);
    assert(snag_session_packet_set(&sent, SNAG_SESSION_OUTPUT, "x", 1u) == 0);
    assert(snag_session_packet_write(pair[1], &sent) < 0);
    assert(close(pair[1]) == 0);

#if defined(__NetBSD__) && !defined(LOCAL_PEEREID)
    /* Missing kernel metadata never authenticates a frame. */
    assert(snag_session_stream_pair(pair) == 0);
    int disabled = 0;
    assert(setsockopt(pair[1], 0, LOCAL_CREDS, &disabled, sizeof(disabled)) == 0);
    assert(write(pair[0], "x", 1u) == 1);
    assert(snag_session_peer_verify(pair[1]) < 0 && errno == EPROTO);
    char peeked;
    assert(read(pair[1], &peeked, 1u) == 1 && peeked == 'x');
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);

    /* Ancillary rights cannot masquerade as credentials or leak a descriptor
     * into the verifier. Neither a successful nor a refused peek consumes data. */
    assert(snag_session_stream_pair(pair) == 0);
    int passed = open("/dev/null", O_RDONLY);
    assert(passed >= 0);
    size_t control_size = CMSG_SPACE(sizeof(passed));
    void *control = calloc(1u, control_size);
    assert(control);
    struct iovec data = {(void *)"x", 1u};
    struct msghdr message = {0};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = control_size;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(passed));
    memcpy(CMSG_DATA(header), &passed, sizeof(passed));
    assert(sendmsg(pair[0], &message, 0) == 1);
    free(control);
    int available = dup(passed);
    assert(available >= 0 && close(available) == 0);
    assert(snag_session_peer_verify(pair[1]) < 0 && errno == EPROTO);
    assert(dup(passed) == available && close(available) == 0);
    assert(snag_session_peer_verify(pair[1]) < 0 && errno == EPROTO);
    assert(dup(passed) == available && close(available) == 0);
    assert(read(pair[1], &peeked, 1u) == 1 && peeked == 'x');
    assert(close(passed) == 0 && close(pair[0]) == 0 && close(pair[1]) == 0);
#endif

    const char *temp = getenv("TMPDIR");
    char *root = snag_path_join(temp ? temp : "/tmp",
        "snag-session-host-with-a-path-longer-than-the-unix-socket-address-limit-"
        "and-a-held-directory-retained-across-a-parent-rename-XXXXXX");
    assert(root && mkdtemp(root));
    int dir = snag_open_read(root, true);
    assert(dir >= 0);
    char *moved = malloc(strlen(root) + sizeof("-moved"));
    assert(moved);
    (void)sprintf(moved, "%s-moved", root);
    assert(rename(root, moved) == 0 && mkdir(root, 0700) == 0);
    char *socket_path = snag_path_join(moved, SNAG_SESSION_ENDPOINT);
    assert(socket_path);
    struct stat cwd_before, cwd_after;
    assert(stat(".", &cwd_before) == 0);
    int lock = snag_open_private_append_at(dir, "lock", true);
    assert(lock >= 0 && snag_lock_file(lock, false) == 0);
    struct snag_session_listener listener, other;
    assert(snag_session_listener_open(&listener, dir, root, -1) < 0 && errno == EBADF);
    assert(snag_session_listener_open(&listener, dir, root, lock) == 0);
    assert(snag_session_listener_open(&other, dir, root, lock) < 0 && errno == EADDRINUSE);
    /* The stale-endpoint probe connected but did not reserve an attachment. */
    int peer = snag_session_listener_accept(&listener);
    if (peer >= 0)
        assert(close(peer) == 0);
    else {
#ifdef __APPLE__
        /* SO_NOSIGPIPE rejects this already-closed probe with EINVAL. */
        assert(errno == ECONNRESET || errno == EINVAL);
#else
        assert(errno == ECONNRESET); /* EOF before a deferred credential. */
#endif
    }
    int client = snag_session_endpoint_connect(dir, root);
    assert(client >= 0);
    peer = snag_session_listener_accept(&listener);
    assert(peer >= 0 && (fcntl(peer, F_GETFL) & O_NONBLOCK));
    assert(snag_session_packet_set(&sent, SNAG_SESSION_RESERVE, NULL, 0u) == 0);
    assert(snag_session_packet_write(client, &sent) == 1);
    assert(snag_session_peer_verify(peer) == 1);
    assert(snag_session_peer_verify(peer) == 1);
    received = (struct snag_session_packet){0};
    assert(snag_session_packet_read(peer, &received) == 1);
    assert(snag_session_packet_type(&received) == SNAG_SESSION_RESERVE);
    assert(close(client) == 0 && close(peer) == 0);
    if (geteuid() == 0u) {
        /* Deliberately expose only this disposable fixture to reach native
         * peer authentication independently of the directory permission gate. */
        assert(fchmod(dir, 0711) == 0);
        assert(chmod(socket_path, 0666) == 0);
        pid_t stranger = fork();
        assert(stranger >= 0);
        if (!stranger) {
            struct sockaddr_un address = {.sun_family = AF_UNIX};
#ifndef __linux__
            address.sun_len = sizeof(address);
#endif
            if (setgid(65534u) < 0 || setuid(65534u) < 0) _exit(1);
            if (fchdir(dir) < 0) _exit(2);
            int raw = socket(AF_UNIX, SOCK_STREAM, 0);
            if (raw < 0) _exit(2);
            int length =
                snprintf(address.sun_path, sizeof(address.sun_path), "%s", SNAG_SESSION_ENDPOINT);
            if (length < 0 || (size_t)length >= sizeof(address.sun_path)) _exit(3);
            if (connect(raw, (const struct sockaddr *)&address, sizeof(address)) < 0) _exit(4);
            if (write(raw, "x", 1u) != 1) _exit(5);
            _exit(0);
        }
        int result;
        assert(
            waitpid(stranger, &result, 0) == stranger && WIFEXITED(result) && !WEXITSTATUS(result));
        assert(snag_session_listener_accept(&listener) < 0 && errno == EACCES);
        assert(fchmod(dir, 0700) == 0);
        assert(chmod(socket_path, 0600) == 0);
    }
    /* Closing an old owner must not unlink a replacement endpoint. */
    assert(snag_rename_at(dir, SNAG_SESSION_ENDPOINT, dir, "old.sock") == 0);
    assert(snag_session_listener_open(&other, dir, root, lock) == 0);
    snag_session_listener_close(&listener);
    struct stat st;
    assert(snag_lstat_at(dir, SNAG_SESSION_ENDPOINT, &st) == 0 && S_ISSOCK(st.st_mode));
    snag_session_listener_close(&other);
    assert(snag_unlink_at(dir, "old.sock", false) == 0);
    /* A crashed listener leaves a recoverable socket, never a writable file
     * or symlink that cleanup may remove. */
    assert(snag_session_listener_open(&listener, dir, root, lock) == 0);
    assert(close(listener.fd) == 0 && close(listener.dir_fd) == 0);
    assert(snag_session_listener_open(&listener, dir, root, lock) == 0);
    snag_session_listener_close(&listener);
    int regular = snag_open_private_append_at(dir, SNAG_SESSION_ENDPOINT, true);
    assert(regular >= 0 && close(regular) == 0);
    assert(snag_session_listener_open(&listener, dir, root, lock) < 0 && errno == EACCES);
    assert(snag_lstat_at(dir, SNAG_SESSION_ENDPOINT, &st) == 0 && S_ISREG(st.st_mode));
    assert(snag_unlink_at(dir, SNAG_SESSION_ENDPOINT, false) == 0);
    assert(symlink("lock", socket_path) == 0);
    assert(snag_session_listener_open(&listener, dir, root, lock) < 0 && errno == EACCES);
    assert(snag_unlink_at(dir, SNAG_SESSION_ENDPOINT, false) == 0);
    assert(fchmod(dir, 0755) == 0);
    assert(snag_session_listener_open(&listener, dir, root, lock) < 0 && errno == EACCES);
    assert(fchmod(dir, 0700) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        int rc = snag_lock_file(lock, false);
        _exit(rc < 0 && (errno == EAGAIN || errno == EACCES) ? 0 : 1);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(close(lock) == 0 && snag_unlink_at(dir, "lock", false) == 0 && close(dir) == 0);
    assert(rmdir(root) == 0 && rmdir(moved) == 0);
    assert(stat(".", &cwd_after) == 0 && cwd_before.st_dev == cwd_after.st_dev &&
           cwd_before.st_ino == cwd_after.st_ino);
    free(moved);
    free(socket_path);
    free(root);
#else
    assert(!snag_session_host_supported());
    (void)received;
#endif
}

#if defined(__linux__) && !defined(_WIN32)
static void
test_session_process(void)
{
    int saved[3], report[2];
    for (int fd = 0; fd < 3; ++fd) {
        saved[fd] = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        assert(saved[fd] >= 0);
    }
    assert(fflush(NULL) == 0);
    int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
    assert(sink >= 0 && dup2(sink, STDOUT_FILENO) == STDOUT_FILENO);
    struct snag_session_process process;
    int rejected = snag_session_process_start(&process), saved_errno = errno;
    assert(dup2(saved[1], STDOUT_FILENO) == STDOUT_FILENO && close(sink) == 0);
    assert(rejected < 0 && saved_errno == ENOTTY && process.peer == -1);
    assert(pipe(report) == 0);
    int outer = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    assert(outer >= 0 && grantpt(outer) == 0 && unlockpt(outer) == 0);
    int screen = open(ptsname(outer), O_RDWR | O_NOCTTY | O_CLOEXEC);
    assert(screen >= 0);
    struct winsize geometry = {.ws_row = 41u, .ws_col = 117u};
    assert(ioctl(screen, TIOCSWINSZ, &geometry) == 0);
    struct termios before, after;
    assert(tcgetattr(screen, &before) == 0);
    struct stat original;
    assert(fstat(screen, &original) == 0);
    for (int fd = 0; fd < 3; ++fd) assert(dup2(screen, fd) == fd);
    int frontend = snag_session_process_start(&process);
    if (!frontend) {
        (void)alarm(5u);
        for (int fd = 0; fd < 3; ++fd) assert(close(saved[fd]) == 0);
        struct snag_session_process foreign = {.slave = screen};
        assert(snag_session_process_redraw(&foreign) < 0 && errno == ENOTTY);
        assert(snag_session_process_redraw(&process) == 0);
        assert(close(outer) == 0 && close(screen) == 0 && close(report[0]) == 0);
        assert(getsid(0) == getpid() && tcgetsid(STDIN_FILENO) == getpid());
        assert(tcgetpgrp(STDIN_FILENO) == getpgrp());
        struct stat private;
        assert(fstat(STDIN_FILENO, &private) == 0 && private.st_rdev != original.st_rdev);
        assert(ioctl(STDIN_FILENO, TIOCGWINSZ, &geometry) == 0);
        assert(geometry.ws_row == 41u && geometry.ws_col == 117u);
        assert(tcgetattr(STDIN_FILENO, &after) == 0 && after.c_lflag == before.c_lflag);
        assert(fcntl(process.master, F_GETFL) & O_NONBLOCK);
        assert(fcntl(process.peer, F_GETFD) & FD_CLOEXEC);
        struct snag_session_packet packet = {0};
        int rc;
        do {
            rc = snag_session_packet_read(process.peer, &packet);
            if (!rc) (void)snag_sleep_ms(1u);
        } while (!rc);
        assert(rc == 1 && snag_session_packet_type(&packet) == SNAG_SESSION_INPUT);
        assert(snag_session_packet_length(&packet) == 5u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "hello", 5u));
        packet = (struct snag_session_packet){0};
        do {
            rc = snag_session_packet_read(process.peer, &packet);
            if (!rc) (void)snag_sleep_ms(1u);
        } while (!rc);
        assert(rc < 0);
        /* The real terminal and frontend peer are gone. The owner can still
         * write/drain its private PTY, then cleanly release it itself. */
        assert(write(STDOUT_FILENO, "alive", 5u) == 5);
        char bytes[16];
        ssize_t count;
        do {
            count = read(process.master, bytes, sizeof(bytes));
            if (count < 0 && errno == EAGAIN) (void)snag_sleep_ms(1u);
        } while (count < 0 && errno == EAGAIN);
        assert(count == 5 && !memcmp(bytes, "alive", 5u));
        snag_session_process_close(&process);
        assert(write(report[1], "survived", 8u) == 8);
        assert(close(report[1]) == 0);
        _exit(0);
    }
    for (int fd = 0; fd < 3; ++fd) {
        assert(dup2(saved[fd], fd) == fd && close(saved[fd]) == 0);
    }
    assert(frontend == 1 && process.master == -1 && process.slave == -1);
    assert(tcgetattr(screen, &after) == 0);
    assert(after.c_lflag == before.c_lflag && after.c_iflag == before.c_iflag);
    assert(after.c_oflag == before.c_oflag && after.c_cflag == before.c_cflag);
    assert(!memcmp(after.c_cc, before.c_cc, sizeof(before.c_cc)));
    assert(close(outer) == 0 && close(screen) == 0 && close(report[1]) == 0);
    struct snag_session_packet packet = {0};
    assert(snag_session_packet_set(&packet, SNAG_SESSION_INPUT, "hello", 5u) == 0);
    assert(snag_session_packet_write(process.peer, &packet) == 1);
    snag_session_process_close(&process);
    struct pollfd ready = {.fd = report[0], .events = POLLIN};
    assert(poll(&ready, 1u, 5000) > 0);
    char result[16];
    ssize_t length = read(report[0], result, sizeof(result));
    int status;
    assert(waitpid((pid_t)process.child, &status, 0) == (pid_t)process.child);
    assert(close(report[0]) == 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(length == 8 && !memcmp(result, "survived", 8u));
}

static void
relay_send_frame(int fd, enum snag_session_message type, const void *bytes, size_t len)
{
    struct snag_session_packet packet = {0};
    if (type == SNAG_SESSION_COMMIT) {
        struct snag_terminal_profile profile = {.term = "xterm"};
        assert(len == 4u && snag_session_commit_set(&packet, bytes, &profile) == 0);
    } else
        assert(snag_session_packet_set(&packet, type, bytes, len) == 0);
    assert(snag_session_packet_write(fd, &packet) == 1);
}

static void
client_receive_frame(struct snag_session_client *client, int fd, enum snag_session_message type,
    struct snag_session_packet *packet)
{
    *packet = (struct snag_session_packet){0};
    for (unsigned int i = 0u; i < 1000u; ++i) {
        enum snag_session_message event;
        assert(snag_session_client_step(client, 1, &event) == 0 && !event);
        int rc = snag_session_packet_read(fd, packet);
        assert(rc >= 0);
        if (rc == 1) {
            assert(snag_session_packet_type(packet) == type);
            return;
        }
    }
    assert(!"client frame timed out");
}

static void
client_wait_event(struct snag_session_client *client, enum snag_session_message type)
{
    for (unsigned int i = 0u; i < 1000u; ++i) {
        enum snag_session_message event;
        assert(snag_session_client_step(client, 1, &event) == 0);
        if (event) {
            assert(event == type);
            return;
        }
    }
    assert(!"client event timed out");
}

static void
terminal_expect(
    pid_t child, int peer, enum snag_session_message type, struct snag_session_packet *packet)
{
    uint64_t deadline = snag_monotonic_ms() + 5000u;
    *packet = (struct snag_session_packet){0};
    for (;;) {
        int rc = snag_session_packet_read(peer, packet);
        bool okay = rc >= 0 && snag_monotonic_ms() < deadline;
        if (!okay) {
            /* Only this fixture's unreaped child can own this PID. */
            (void)kill(child, SIGKILL);
            int status;
            (void)waitpid(child, &status, 0);
        }
        assert(okay);
        if (!rc) {
            (void)snag_sleep_ms(1u);
            continue;
        }
        if (snag_session_packet_type(packet) == type) return;
        assert(snag_session_packet_type(packet) == SNAG_SESSION_RESIZE);
        *packet = (struct snag_session_packet){0};
    }
}

static void
test_session_terminal(void)
{
    for (unsigned int trial = 0u; trial < 4u; ++trial) {
        int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
        int slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC);
        assert(slave >= 0);
        struct termios original, current;
        assert(tcgetattr(slave, &original) == 0);
        int flags = fcntl(slave, F_GETFL), pair[2];
        assert(flags >= 0 && snag_session_stream_pair(pair) == 0);
        struct winsize size = {.ws_row = 30u, .ws_col = 91u};
        assert(ioctl(slave, TIOCSWINSZ, &size) == 0);
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            (void)alarm(10u);
            assert(close(master) == 0 && close(pair[0]) == 0);
            assert(setsid() >= 0 && ioctl(slave, TIOCSCTTY, 0) == 0);
            for (int fd = 0; fd < 3; ++fd) assert(dup2(slave, fd) == fd);
            assert(close(slave) == 0);
            char error[256];
            assert(setenv("TERM", "xterm", 1) == 0);
            struct snag_session_typeahead typeahead = {.bytes.max = 1024u};
            if (trial == 1u) assert(snag_buf_append(&typeahead.bytes, "prefix", 6u) == 0);
            int rc = snag_session_client_terminal(
                pair[1], trial == 0u, 0u, NULL, NULL, &typeahead, error, sizeof(error));
            assert(!typeahead.bytes.len);
            assert(typeahead.signal == (trial == 1u ? SIGTERM : 0));
            if (trial == 1u) {
                volatile sig_atomic_t cancelled = SIGTERM;
                typeahead.cancelled = &cancelled;
                assert(snag_buf_append(&typeahead.bytes, "unsent", 6u) == 0);
                assert(snag_session_client_terminal(-1, false, 0u, NULL, NULL, &typeahead, error,
                           sizeof(error)) == 128 + SIGTERM);
                assert(typeahead.signal == SIGTERM && typeahead.bytes.len == 6u);
            }
            snag_buf_free(&typeahead.bytes);
            int expected = trial == 0u ? 7 : trial == 1u ? 128 + SIGTERM : trial == 2u ? 0 : -1;
            _exit(rc == expected ? 0 : 1);
        }
        assert(close(pair[1]) == 0);
        struct snag_session_packet packet;
        if (trial) {
            terminal_expect(child, pair[0], SNAG_SESSION_RESERVE, &packet);
            relay_send_frame(pair[0], SNAG_SESSION_READY, NULL, 0u);
            terminal_expect(child, pair[0], SNAG_SESSION_COMMIT, &packet);
            relay_send_frame(pair[0], SNAG_SESSION_READY, NULL, 0u);
            terminal_expect(child, pair[0], SNAG_SESSION_BOUND, &packet);
            if (trial == 1u) {
                terminal_expect(child, pair[0], SNAG_SESSION_INPUT, &packet);
                assert(snag_session_packet_length(&packet) == 6u);
                assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "prefix", 6u));
            }
        } else
            terminal_expect(child, pair[0], SNAG_SESSION_RESIZE, &packet);
        assert(tcgetattr(slave, &current) == 0 && !(current.c_lflag & (ICANON | ISIG | ECHO)));
        assert(fcntl(slave, F_GETFL) == flags);
        relay_send_frame(pair[0], SNAG_SESSION_OUTPUT, "native-screen", 13u);
        char output[64];
        ssize_t length = -1;
        for (unsigned int i = 0u; i < 1000u && length < 0; ++i) {
            length = read(master, output, sizeof(output));
            assert(length >= 0 || errno == EAGAIN);
            if (length < 0) (void)snag_sleep_ms(1u);
        }
        assert(length == 13 && !memcmp(output, "native-screen", 13u));
        terminal_expect(child, pair[0], SNAG_SESSION_OUTPUT_ACK, &packet);
        assert(snag_session_packet_length(&packet) == 2u);
        assert(packet.bytes[SNAG_SESSION_HEADER] == 13u);
        assert(packet.bytes[SNAG_SESSION_HEADER + 1u] == 0u);
        assert(write(master, "keys", 4u) == 4);
        terminal_expect(child, pair[0], SNAG_SESSION_INPUT, &packet);
        assert(snag_session_packet_length(&packet) == 4u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "keys", 4u));
        if (!trial) {
            relay_send_frame(pair[0], SNAG_SESSION_SUSPEND, NULL, 0u);
            pid_t stopped = 0;
            int status;
            for (unsigned int i = 0u; i < 1000u && !stopped; ++i) {
                stopped = waitpid(child, &status, WUNTRACED | WNOHANG);
                assert(stopped >= 0);
                if (!stopped) (void)snag_sleep_ms(1u);
            }
            if (!stopped) {
                (void)kill(child, SIGKILL);
                (void)waitpid(child, &status, 0);
            }
            assert(stopped == child && WIFSTOPPED(status));
            assert(tcgetattr(slave, &current) == 0 && current.c_lflag == original.c_lflag);
            size.ws_row = 39u;
            size.ws_col = 105u;
            assert(ioctl(slave, TIOCSWINSZ, &size) == 0 && kill(child, SIGCONT) == 0);
            terminal_expect(child, pair[0], SNAG_SESSION_COMMIT, &packet);
            assert(snag_session_packet_length(&packet) == SNAG_SESSION_COMMIT_BYTES);
            assert(packet.bytes[SNAG_SESSION_HEADER] == 39u);
            assert(packet.bytes[SNAG_SESSION_HEADER + 2u] == 105u);
            relay_send_frame(pair[0], SNAG_SESSION_READY, NULL, 0u);
            assert(write(master, "more", 4u) == 4);
            terminal_expect(child, pair[0], SNAG_SESSION_BOUND, &packet);
            terminal_expect(child, pair[0], SNAG_SESSION_INPUT, &packet);
            assert(snag_session_packet_length(&packet) == 4u);
            assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "more", 4u));
            unsigned char code = 7u;
            relay_send_frame(pair[0], SNAG_SESSION_EXIT, &code, 1u);
        } else if (trial == 1u)
            assert(kill(child, SIGTERM) == 0);
        else {
            if (trial == 2u) {
                relay_send_frame(pair[0], SNAG_SESSION_QUITTING, NULL, 0u);
                assert(snag_sleep_ms(20u) == 0);
                assert(waitpid(child, NULL, WNOHANG) == 0);
            }
            assert(close(pair[0]) == 0);
            pair[0] = -1;
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(tcgetattr(slave, &current) == 0);
        assert(current.c_iflag == original.c_iflag && current.c_oflag == original.c_oflag);
        assert(current.c_lflag == original.c_lflag && current.c_cflag == original.c_cflag);
        assert(!memcmp(current.c_cc, original.c_cc, sizeof(current.c_cc)));
        assert(fcntl(slave, F_GETFL) == flags);
        /* A plain-output frontend must not add ANSI resets on any exit path. */
        length = read(master, output, sizeof(output));
        assert(length == 0 || (length < 0 && (errno == EAGAIN || errno == EIO)));
        if (pair[0] >= 0) assert(close(pair[0]) == 0);
        assert(close(master) == 0 && close(slave) == 0);
    }
}

static void
test_session_voice_client(void)
{
    for (unsigned int trial = 0u; trial < 9u; ++trial) {
        int terminal[2], source[2], target[2];
        assert(snag_session_stream_pair(terminal) == 0);
        assert(snag_session_stream_pair(source) == 0);
        assert(snag_session_stream_pair(target) == 0);
        struct snag_session_client client;
        assert(snag_session_client_init(&client, terminal[0], source[0]) == 0);
        client.profile = (struct snag_terminal_profile){.term = "xterm"};
        unsigned char request[SNAG_ID_HEX_LEN + SNAG_SESSION_VOICE_BYTES] = {0};
        memset(request, 'a', SNAG_ID_HEX_LEN);
        memset(request + SNAG_ID_HEX_LEN, 42, 16u);
        request[sizeof(request) - 1u] = SNAG_SESSION_VOICE_ON;
        relay_send_frame(source[1], SNAG_SESSION_SWITCH, request, sizeof(request));
        client_wait_event(&client, SNAG_SESSION_SWITCH);
        assert(client.event_length == SNAG_ID_HEX_LEN && client.voice_offered);
        assert(!memcmp(client.event_data, request, SNAG_ID_HEX_LEN));
        assert(snag_session_client_resize(&client, 24u, 80u) == 0);
        struct snag_session_packet resize;
        client_receive_frame(&client, source[1], SNAG_SESSION_RESIZE, &resize);
        assert(snag_session_client_attach(&client, target[0]) == 0);
        struct snag_session_packet packet;
        client_receive_frame(&client, target[1], SNAG_SESSION_RESERVE, &packet);
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        client_receive_frame(&client, target[1], SNAG_SESSION_OFFER, &packet);
        assert(snag_session_packet_length(&packet) == SNAG_SESSION_VOICE_BYTES);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, request + SNAG_ID_HEX_LEN,
            SNAG_SESSION_VOICE_BYTES));
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
        client.target_deadline = snag_session_clock_ms() + 1000u;
        relay_send_frame(target[1], SNAG_SESSION_PROGRESS, NULL, 0u);
        enum snag_session_message event;
        assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
        assert(client.target_deadline > snag_session_clock_ms() + 1000u);
        assert(client.peer == source[0] && !client.peer_draining);
        if (trial == 6u) {
            relay_send_frame(target[1], SNAG_SESSION_ERROR, "unavailable", 11u);
            client_wait_event(&client, SNAG_SESSION_ERROR);
            assert(client.peer == source[0] && !client.peer_draining && !client.voice_offered);
            assert(write(terminal[1], "source", 6u) == 6);
            client_receive_frame(&client, source[1], SNAG_SESSION_INPUT, &packet);
        } else {
            relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
            client_receive_frame(&client, source[1], SNAG_SESSION_RELEASE, &packet);
            assert(snag_session_packet_length(&packet) == 16u);
            assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, request + SNAG_ID_HEX_LEN, 16u));
            assert(client.peer == source[0] && client.peer_draining);
            unsigned char released[17];
            memcpy(released, request + SNAG_ID_HEX_LEN, 16u);
            released[16] = (unsigned char)trial;
            if (trial == 4u) {
                released[0] ^= 1u;
                released[16] = SNAG_SESSION_VOICE_ON;
            }
            if (trial != 3u)
                relay_send_frame(source[1], SNAG_SESSION_RELEASED, released, sizeof(released));
            if (trial < 4u) assert(shutdown(source[1], SHUT_WR) == 0);
            if (trial < 3u) {
                client_wait_event(&client, SNAG_SESSION_READY);
                client_receive_frame(&client, target[1], SNAG_SESSION_BOUND, &packet);
                assert(snag_session_packet_length(&packet) == 1u);
                assert(packet.bytes[SNAG_SESSION_HEADER] == trial);
                assert(!client.voice_offered && !client.voice_released);
            } else {
                int rc = 0;
                for (unsigned int i = 0u; i < 1000u && !rc; ++i) {
                    rc = snag_session_client_step(&client, 1, &event);
                    assert(!event);
                }
                assert(trial == 3u ? rc == 1 : rc < 0 && errno == EPROTO);
                assert(client.peer != target[0]);
                packet = (struct snag_session_packet){0};
                assert(snag_session_packet_read(target[1], &packet) == 0);
            }
        }
        snag_session_client_close(&client);
        assert(close(terminal[1]) == 0 && close(source[1]) == 0 && close(target[1]) == 0);
    }
}

static void
test_session_client(void)
{
    int terminal[2], source[2], target[2];
    assert(snag_session_stream_pair(terminal) == 0);
    assert(snag_session_stream_pair(source) == 0);
    struct snag_session_client client;
    assert(snag_session_client_init(&client, terminal[0], source[0]) == 0);
    client.profile = (struct snag_terminal_profile){.term = "xterm"};
    struct snag_session_packet packet = {0};
    assert(write(terminal[1], "input", 5u) == 5);
    client_receive_frame(&client, source[1], SNAG_SESSION_INPUT, &packet);
    assert(snag_session_packet_length(&packet) == 5u);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "input", 5u));

    /* No fragment of a header is ever printed to the user's terminal. */
    assert(snag_session_packet_set(&packet, SNAG_SESSION_OUTPUT, "hello", 5u) == 0);
    unsigned char bytes[SNAG_SESSION_FRAME_MAX];
    for (size_t i = 0u; i < packet.used; ++i) {
        assert(write(source[1], packet.bytes + i, 1u) == 1);
        enum snag_session_message event;
        assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
        assert(read(terminal[1], bytes, sizeof(bytes)) < 0 && errno == EAGAIN);
    }
    enum snag_session_message event;
    assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
    assert(read(terminal[1], bytes, sizeof(bytes)) == 5 && !memcmp(bytes, "hello", 5u));
    assert(!client.ansi_output);
    client_receive_frame(&client, source[1], SNAG_SESSION_OUTPUT_ACK, &packet);
    assert(snag_session_packet_length(&packet) == 2u);
    assert(packet.bytes[SNAG_SESSION_HEADER] == 5u && !packet.bytes[SNAG_SESSION_HEADER + 1u]);
    assert(snag_session_client_resize(&client, 0u, 80u) < 0 && errno == EINVAL);
    assert(snag_session_client_resize(&client, 65536u, 80u) < 0 && errno == EINVAL);
    assert(snag_session_client_resize(&client, 39u, 123u) == 0);
    client_receive_frame(&client, source[1], SNAG_SESSION_RESIZE, &packet);
    const unsigned char geometry[] = {39u, 0u, 123u, 0u};
    assert(snag_session_packet_length(&packet) == sizeof(geometry));
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, geometry, sizeof(geometry)));

    /* Refusal, EOF, timeout and an older peer retain the source attachment. */
    for (unsigned int failure = 0u; failure < 8u; ++failure) {
        assert(snag_session_stream_pair(target) == 0);
        assert(snag_session_client_attach(&client, target[0]) == 0);
        client_receive_frame(&client, target[1], SNAG_SESSION_RESERVE, &packet);
        assert(client.peer == source[0]);
        if (failure >= 3u && failure < 6u) {
            relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
            client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
            assert(client.phase == SNAG_CLIENT_COMMITTING);
        }
        assert(write(terminal[1], "source", 6u) == 6);
        client_receive_frame(&client, source[1], SNAG_SESSION_INPUT, &packet);
        assert(snag_session_packet_length(&packet) == 6u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "source", 6u));
        if (failure == 6u) {
            assert(snag_session_packet_set(&packet, SNAG_SESSION_READY, NULL, 0u) == 0);
            packet.bytes[2] = 2u;
            assert(snag_session_packet_write(target[1], &packet) == 1);
        } else if (failure == 7u) {
            client.replacement_requested = true;
            assert(close(target[1]) == 0);
        } else if (failure % 3u == 0u) {
            relay_send_frame(target[1], SNAG_SESSION_ERROR, "busy", 4u);
        } else if (failure % 3u == 1u) {
            assert(close(target[1]) == 0);
        } else
            client.target_deadline = 1u;
        assert(write(terminal[1], "pending", 7u) == 7);
        client_wait_event(&client, SNAG_SESSION_ERROR);
        assert(client.peer == source[0] && client.target == -1);
        assert(client.event_length > 0u);
        if (failure == 7u)
            assert(!strcmp((char *)client.event_data,
                "running owner does not support moving an occupied terminal; "
                "detach the old terminal first"));
        client_receive_frame(&client, source[1], SNAG_SESSION_INPUT, &packet);
        assert(snag_session_packet_length(&packet) == 7u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "pending", 7u));
        if (failure % 3u != 1u) assert(close(target[1]) == 0);
    }
    assert(snag_session_client_error(&client, "destination busy") == 0);
    client_receive_frame(&client, source[1], SNAG_SESSION_ERROR, &packet);
    assert(snag_session_packet_length(&packet) == 16u);

    /* Real terminal backpressure must finish old output before switching. */
    int small = 1024;
    assert(setsockopt(terminal[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    unsigned char output[SNAG_SESSION_FRAME_MAX];
    for (size_t i = 0u; i < sizeof(output); ++i) output[i] = (unsigned char)i;
    relay_send_frame(source[1], SNAG_SESSION_OUTPUT, output, sizeof(output));
    for (unsigned int i = 0u; i < 100u && (!client.output_pending || !client.terminal_offset); ++i)
        assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
    assert(client.output_pending && client.terminal_offset > 0u);
    assert(client.terminal_offset < sizeof(output));
    assert(snag_session_stream_pair(target) == 0);
    assert(snag_session_client_attach(&client, target[0]) == 0);
    client_receive_frame(&client, target[1], SNAG_SESSION_RESERVE, &packet);
    relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
    client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, geometry, sizeof(geometry)));
    assert(client.peer == source[0]);
    relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
    for (unsigned int i = 0u; i < 100u && client.phase != SNAG_CLIENT_READY; ++i)
        assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
    assert(client.phase == SNAG_CLIENT_READY && client.peer == source[0]);
    packet = (struct snag_session_packet){0};
    assert(snag_session_packet_read(target[1], &packet) == 0);
    assert(write(terminal[1], "held", 4u) == 4);
    size_t received = 0u;
    size_t acknowledged = 0u;
    bool switched = false;
    bool source_closed = false;
    struct snag_session_packet ack = {0};
    for (unsigned int i = 0u; i < 1000u && (!switched || received < sizeof(output)); ++i) {
        assert(snag_session_client_step(&client, 1, &event) == 0);
        if (event) {
            assert(event == SNAG_SESSION_READY && !switched);
            switched = true;
        }
        ssize_t n = read(terminal[1], bytes + received, sizeof(bytes) - received);
        assert(n >= 0 || errno == EAGAIN);
        if (n > 0) received += (size_t)n;
        while (!source_closed) {
            int rc = snag_session_packet_read(source[1], &ack);
            if (rc < 0) {
                assert(errno == ECONNRESET);
                assert(close(source[1]) == 0);
                source_closed = true;
                break;
            }
            if (!rc) break;
            assert(snag_session_packet_type(&ack) == SNAG_SESSION_OUTPUT_ACK);
            assert(snag_session_packet_length(&ack) == 2u);
            size_t offset = (size_t)ack.bytes[SNAG_SESSION_HEADER] |
                            (size_t)ack.bytes[SNAG_SESSION_HEADER + 1u] << 8u;
            assert(offset > acknowledged && offset <= sizeof(output));
            acknowledged = offset;
            ack = (struct snag_session_packet){0};
        }
    }
    assert(switched && received == sizeof(output) && !memcmp(bytes, output, sizeof(output)));
    assert(client.ansi_output);
    assert(source_closed && acknowledged == sizeof(output));
    client_receive_frame(&client, target[1], SNAG_SESSION_BOUND, &packet);
    assert(!snag_session_packet_length(&packet));
    client_receive_frame(&client, target[1], SNAG_SESSION_INPUT, &packet);
    assert(snag_session_packet_length(&packet) == 4u);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "held", 4u));

    /* Suspension resumes the same reservation through the repaint handshake. */
    relay_send_frame(target[1], SNAG_SESSION_SUSPEND, NULL, 0u);
    client_wait_event(&client, SNAG_SESSION_SUSPEND);
    assert(snag_session_client_continue(&client) == 0);
    assert(client.peer == -1 && client.target == target[0]);
    client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
    relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
    client_wait_event(&client, SNAG_SESSION_READY);
    assert(client.peer == target[0] && client.target == -1);
    client_receive_frame(&client, target[1], SNAG_SESSION_BOUND, &packet);
    relay_send_frame(target[1], SNAG_SESSION_SWITCH, "12345678", 8u);
    client_wait_event(&client, SNAG_SESSION_SWITCH);
    assert(!strcmp((const char *)client.event_data, "12345678"));
    relay_send_frame(target[1], SNAG_SESSION_SWITCH, "bad/name", 8u);
    assert(snag_session_client_step(&client, 1, &event) < 0 && errno == EPROTO);
    snag_session_client_close(&client);
    assert(close(terminal[1]) == 0 && close(target[1]) == 0);

    /* Input already readable alongside the final ACK belongs to the source. */
    const size_t input_lengths[] = {1u, sizeof(bytes)};
    for (size_t trial = 0u; trial < sizeof(input_lengths) / sizeof(input_lengths[0]); ++trial) {
        size_t length = input_lengths[trial];
        assert(snag_session_stream_pair(terminal) == 0);
        assert(snag_session_stream_pair(source) == 0);
        assert(snag_session_stream_pair(target) == 0);
        assert(snag_session_client_init(&client, terminal[0], source[0]) == 0);
        client.profile = (struct snag_terminal_profile){.term = "xterm"};
        assert(snag_session_client_attach(&client, target[0]) == 0);
        client_receive_frame(&client, target[1], SNAG_SESSION_RESERVE, &packet);
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
        memset(bytes, 's', length);
        assert(write(terminal[1], bytes, length) == (ssize_t)length);
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        assert(snag_session_client_step(&client, 1, &event) == 0);
        assert(!event && client.peer == source[0] && client.phase == SNAG_CLIENT_READY);
        assert(snag_session_packet_type(&client.input) == SNAG_SESSION_INPUT);
        assert(snag_session_packet_length(&client.input) == length);
        packet = (struct snag_session_packet){0};
        assert(snag_session_packet_read(target[1], &packet) == 0);
        int engine[2];
        assert(snag_session_stream_pair(engine) == 0);
        struct snag_session_relay relay;
        assert(snag_session_relay_init(&relay, engine[0], source[1]) == 0);
        bool switched = false;
        for (unsigned int i = 0u; i < 100u && !switched; ++i) {
            assert(snag_session_client_step(&client, 1, &event) == 0);
            assert(!event || event == SNAG_SESSION_READY);
            switched = event == SNAG_SESSION_READY;
            assert(snag_session_relay_step(&relay, NULL, 1, &event) == 0);
            assert(!event || event == SNAG_SESSION_DETACH);
        }
        assert(switched && relay.peer == -1);
        unsigned char delivered[SNAG_SESSION_FRAME_MAX];
        assert(read(engine[1], delivered, sizeof(delivered)) == (ssize_t)length);
        assert(!memcmp(delivered, bytes, length));
        assert(write(terminal[1], "destination", 11u) == 11);
        client_receive_frame(&client, target[1], SNAG_SESSION_BOUND, &packet);
        client_receive_frame(&client, target[1], SNAG_SESSION_INPUT, &packet);
        assert(snag_session_packet_length(&packet) == 11u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "destination", 11u));
        snag_session_client_close(&client);
        snag_session_relay_close(&relay);
        assert(close(terminal[1]) == 0 && close(engine[1]) == 0 && close(target[1]) == 0);
    }

    /* Accepted cutover drains the source without displaying or acting on late
     * source frames. Later transport failure cannot promise an intact source. */
    for (unsigned int failure = 0u; failure < 2u; ++failure) {
        assert(snag_session_stream_pair(terminal) == 0);
        assert(snag_session_stream_pair(source) == 0);
        assert(snag_session_stream_pair(target) == 0);
        assert(snag_session_client_init(&client, terminal[0], source[0]) == 0);
        client.profile = (struct snag_terminal_profile){.term = "xterm"};
        assert(snag_session_client_attach(&client, target[0]) == 0);
        client_receive_frame(&client, target[1], SNAG_SESSION_RESERVE, &packet);
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        client_receive_frame(&client, target[1], SNAG_SESSION_COMMIT, &packet);
        relay_send_frame(target[1], SNAG_SESSION_READY, NULL, 0u);
        assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
        assert(client.peer_draining && client.peer == source[0]);
        assert(read(source[1], bytes, sizeof(bytes)) == 0);
        relay_send_frame(source[1], SNAG_SESSION_OUTPUT, "late", 4u);
        relay_send_frame(source[1], SNAG_SESSION_SUSPEND, NULL, 0u);
        for (unsigned int i = 0u; i < 4u; ++i) {
            assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
        }
        assert(!client.input.used && !client.output_pending);
        assert(read(terminal[1], bytes, sizeof(bytes)) < 0 && errno == EAGAIN);
        if (failure)
            client.target_deadline = 1u;
        else
            assert(close(target[1]) == 0);
        client_wait_event(&client, SNAG_SESSION_ERROR);
        assert(!strstr((const char *)client.event_data, "retained"));
        assert(strstr((const char *)client.event_data, "after acceptance") ||
               strstr((const char *)client.event_data, "after destination acceptance"));
        assert(snag_session_client_error(&client, "failed") < 0 && errno == ENOTCONN);
        snag_session_client_close(&client);
        assert(close(terminal[1]) == 0 && close(source[1]) == 0);
        if (failure) assert(close(target[1]) == 0);
    }

    /* Initial attachment has no original owner to claim was retained. */
    assert(snag_session_stream_pair(terminal) == 0);
    assert(snag_session_stream_pair(target) == 0);
    assert(snag_session_client_init(&client, terminal[0], -1) == 0);
    assert(snag_session_client_attach(&client, target[0]) == 0);
    client.target_deadline = 1u;
    client_wait_event(&client, SNAG_SESSION_ERROR);
    assert(client.peer == -1 && client.target == -1);
    assert(!strstr((const char *)client.event_data, "retained"));
    snag_session_client_close(&client);
    assert(close(terminal[1]) == 0 && close(target[1]) == 0);

    /* Hard-exit intent crosses a full terminal queue without discarding live
     * bytes. Only peer closure permits dropping its pending display frame. */
    for (unsigned int trial = 0u; trial < 2u; ++trial) {
        assert(snag_session_stream_pair(terminal) == 0);
        assert(snag_session_stream_pair(source) == 0);
        assert(snag_session_client_init(&client, terminal[0], source[0]) == 0);
        assert(setsockopt(terminal[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
        relay_send_frame(source[1], SNAG_SESSION_OUTPUT, output, sizeof(output));
        client_receive_frame(&client, source[1], SNAG_SESSION_OUTPUT_ACK, &packet);
        assert(client.output_pending && client.terminal_offset < sizeof(output));
        if (trial) {
            relay_send_frame(source[1], SNAG_SESSION_QUITTING, NULL, 0u);
            for (unsigned int i = 0u; i < 1000u && !client.quitting; ++i)
                assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
            assert(client.quitting && client.output_pending);
            assert(snag_session_client_step(&client, 1, &event) == 0 && !event);
        }
        assert(close(source[1]) == 0);
        int rc = 0;
        for (unsigned int i = 0u; i < 1000u && !rc; ++i)
            rc = snag_session_client_step(&client, 1, &event);
        assert(rc == 1 && client.peer_ended && !client.output_pending);
        assert(client.quitting == (trial != 0u));
        snag_session_client_close(&client);
        assert(close(terminal[1]) == 0);
    }
}

static void
relay_ack_output(struct snag_session_relay *relay, int peer, size_t offset)
{
    const unsigned char bytes[2] = {(unsigned char)offset, (unsigned char)(offset >> 8u)};
    relay_send_frame(peer, SNAG_SESSION_OUTPUT_ACK, bytes, sizeof(bytes));
    for (unsigned int i = 0u; i < 1000u; ++i) {
        enum snag_session_message event;
        assert(snag_session_relay_step(relay, NULL, 1, &event) == 0 && !event);
        if (!relay->output_length || relay->output_acknowledged == offset) return;
    }
    assert(!"output acknowledgement timed out");
}

static void
relay_receive_frame(struct snag_session_relay *relay, const struct snag_session_listener *listener,
    int fd, enum snag_session_message type, struct snag_session_packet *packet)
{
    *packet = (struct snag_session_packet){0};
    for (unsigned int i = 0u; i < 1000u; ++i) {
        enum snag_session_message event;
        assert(snag_session_relay_step(relay, listener, 1, &event) == 0 && !event);
        int rc = snag_session_packet_read(fd, packet);
        assert(rc >= 0);
        if (rc == 1) {
            assert(snag_session_packet_type(packet) == type);
            if (type == SNAG_SESSION_OUTPUT)
                relay_ack_output(relay, fd, snag_session_packet_length(packet));
            return;
        }
    }
    assert(!"relay frame timed out");
}

static void
relay_wait_event(struct snag_session_relay *relay, const struct snag_session_listener *listener,
    enum snag_session_message type)
{
    for (unsigned int i = 0u; i < 1000u; ++i) {
        enum snag_session_message event;
        assert(snag_session_relay_step(relay, listener, 1, &event) == 0);
        if (event) {
            assert(event == type);
            return;
        }
    }
    assert(!"relay event timed out");
}

static int
relay_reserve(struct snag_session_relay *relay, const struct snag_session_listener *listener,
    int dir, const char *path)
{
    int fd = snag_session_endpoint_connect(dir, path);
    assert(fd >= 0);
    relay_send_frame(fd, SNAG_SESSION_RESERVE, NULL, 0u);
    struct snag_session_packet ready;
    relay_receive_frame(relay, listener, fd, SNAG_SESSION_READY, &ready);
    assert(relay->phase == SNAG_SESSION_RESERVED);
    return fd;
}

static void
relay_status(struct snag_session_relay *relay, const struct snag_session_listener *listener,
    int dir, const char *path, bool attached)
{
    uint64_t generation = relay->generation, deadline = relay->handshake_deadline;
    int peer = relay->peer;
    enum snag_session_phase phase = relay->phase;
    int fd = snag_session_endpoint_connect(dir, path);
    assert(fd >= 0);
    relay_send_frame(fd, SNAG_SESSION_STATUS, NULL, 0u);
    struct snag_session_packet packet;
    relay_receive_frame(relay, listener, fd, SNAG_SESSION_STATUS, &packet);
    assert(snag_session_packet_length(&packet) == 1u);
    assert(packet.bytes[SNAG_SESSION_HEADER] == (unsigned char)attached);
    assert(relay->peer == peer && relay->phase == phase && relay->generation == generation);
    assert(relay->handshake_deadline == deadline);
    assert(close(fd) == 0);
}

static void
relay_output_pressure(struct snag_session_relay *relay, int slave, int client)
{
    int small = 1024;
    assert(setsockopt(relay->peer, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    unsigned char bytes[SNAG_SESSION_FRAME_MAX];
    for (size_t i = 0u; i < sizeof(bytes); ++i) bytes[i] = (unsigned char)(i % 251u);
    size_t written = 0u;
    size_t received = 0u;
    const size_t total = sizeof(bytes) * 16u;
    bool backpressured = false;
    struct snag_session_packet packet = {0};
    for (unsigned int i = 0u; i < 20000u && received < total; ++i) {
        if (written < total) {
            size_t offset = written % sizeof(bytes);
            ssize_t n = write(slave, bytes + offset, sizeof(bytes) - offset);
            assert(n >= 0 || errno == EAGAIN);
            if (n > 0) written += (size_t)n;
        }
        enum snag_session_message event;
        assert(snag_session_relay_step(relay, NULL, 1, &event) == 0 && !event);
        if (relay->output_length && !relay->output.used) backpressured = true;
        /* Withhold consumption/credit between bursts. A PTY read may fit the
         * socket whole; packet tests separately force partial wire writes. */
        if (i % 7u) continue;
        int rc = snag_session_packet_read(client, &packet);
        assert(rc >= 0);
        if (rc != 1) continue;
        assert(snag_session_packet_type(&packet) == SNAG_SESSION_OUTPUT);
        size_t length = snag_session_packet_length(&packet);
        assert(length && length <= total - received);
        if (!received) {
            assert(length > 1u);
            assert(snag_session_relay_control(relay, SNAG_SESSION_DETACH, NULL, 0u) < 0 &&
                   errno == EAGAIN && !relay->closing);
            relay->output_ack_deadline = snag_session_clock_ms() + 100u;
            relay_ack_output(relay, client, length / 2u);
            assert(relay->output_length == length &&
                   relay->output_ack_deadline > snag_session_clock_ms() + 1000u);
            /* Control stays live while the next data frame waits for credit. */
            assert(snag_session_relay_control(relay, SNAG_SESSION_QUITTING, NULL, 0u) == 0);
            struct snag_session_packet control;
            relay_receive_frame(relay, NULL, client, SNAG_SESSION_QUITTING, &control);
            assert(relay->output_length == length);
        }
        for (size_t j = 0u; j < length; ++j) {
            assert(packet.bytes[SNAG_SESSION_HEADER + j] == bytes[(received + j) % sizeof(bytes)]);
        }
        received += length;
        relay_ack_output(relay, client, length);
        packet = (struct snag_session_packet){0};
    }
    if (written != total || received != total || !backpressured)
        fprintf(stderr, "relay pressure: written=%zu received=%zu total=%zu waiting=%d\n", written,
            received, total, backpressured);
    assert(written == total && received == total && backpressured);
    assert(!relay->output.used && snag_session_packet_read(client, &packet) == 0);
}

static void
test_session_relay(void)
{
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", "snag-relay-XXXXXX");
    assert(root && mkdtemp(root));
    int dir = open(root, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    int lock = snag_create_private_at(dir, "lock", true);
    assert(lock >= 0 && snag_lock_file(lock, false) == 0);
    struct snag_session_listener listener;
    assert(snag_session_listener_open(&listener, dir, root, lock) == 0);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    const char *name = ptsname(master);
    assert(name);
    int slave = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(slave >= 0);
    struct termios raw;
    assert(tcgetattr(slave, &raw) == 0);
    raw.c_iflag = raw.c_oflag = raw.c_lflag = 0;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    assert(tcsetattr(slave, TCSANOW, &raw) == 0);
    int pair[2];
    assert(snag_session_stream_pair(pair) == 0);
    struct snag_session_relay relay;
    assert(snag_session_relay_init(&relay, master, pair[0]) == 0);
    assert(fcntl(master, F_GETFL) & O_NONBLOCK);
    assert(fcntl(master, F_GETFD) & FD_CLOEXEC);
    uint64_t initial = relay.generation;
    relay_status(&relay, &listener, dir, root, true);
    struct snag_session_packet packet;
    assert(write(slave, "once", 4u) == 4);
    relay_receive_frame(&relay, &listener, pair[1], SNAG_SESSION_OUTPUT, &packet);
    assert(snag_session_packet_length(&packet) == 4u);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "once", 4u));
    relay_output_pressure(&relay, slave, pair[1]);

    /* A switch request alone never surrenders the source attachment. */
    assert(snag_session_relay_control(&relay, SNAG_SESSION_SWITCH, "12345678", 8u) == 0);
    relay_receive_frame(&relay, &listener, pair[1], SNAG_SESSION_SWITCH, &packet);
    assert(relay.peer == pair[0] && relay.generation == initial && !relay.closing);
    assert(write(slave, "source-retained", 15u) == 15);
    relay_receive_frame(&relay, &listener, pair[1], SNAG_SESSION_OUTPUT, &packet);
    assert(snag_session_packet_length(&packet) == 15u);
    relay_send_frame(pair[1], SNAG_SESSION_ERROR, "destination busy", 16u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_ERROR);
    assert(relay.event_length == 16u);
    assert(!strcmp((const char *)relay.event_data, "destination busy"));
    assert(relay.peer == pair[0] && relay.generation == initial && !relay.closing);

    /* A competing client cannot steal the attachment or consume its input. */
    int competitor = snag_session_endpoint_connect(dir, root);
    assert(competitor >= 0);
    relay_send_frame(competitor, SNAG_SESSION_RESERVE, NULL, 0u);
    relay_receive_frame(&relay, &listener, competitor, SNAG_SESSION_ERROR, &packet);
    assert(relay.peer == pair[0] && relay.generation == initial);
    assert(close(competitor) == 0);
    relay_send_frame(pair[1], SNAG_SESSION_INPUT, "draft", 5u);
    char input[32] = {0};
    ssize_t n = -1;
    for (unsigned int i = 0u; i < 1000u && n < 0; ++i) {
        enum snag_session_message event;
        assert(snag_session_relay_step(&relay, &listener, 1, &event) == 0 && !event);
        n = read(slave, input, sizeof(input));
        assert(n >= 0 || errno == EAGAIN);
    }
    assert(n == 5 && !strcmp(input, "draft"));
    /* A closed terminal must detach promptly even when engine input is full;
     * POLLHUP is reported with events=0 and must not spin until the stall timer. */
    unsigned char blocked[SNAG_SESSION_FRAME_MAX];
    memset(blocked, 'b', sizeof(blocked));
    bool full = false;
    for (unsigned int i = 0u; i < 1024u; ++i) {
        n = write(master, blocked, sizeof(blocked));
        if (n < 0 && errno == EAGAIN) {
            full = true;
            break;
        }
        assert(n > 0);
    }
    assert(full);
    relay_send_frame(pair[1], SNAG_SESSION_INPUT, blocked, sizeof(blocked));
    for (unsigned int i = 0u; i < 100u && !relay.input_pending; ++i) {
        enum snag_session_message event;
        assert(snag_session_relay_step(&relay, &listener, 1, &event) == 0 && !event);
    }
    assert(relay.input_pending && relay.input_deadline > snag_session_clock_ms());
    competitor = snag_session_endpoint_connect(dir, root);
    assert(competitor >= 0);
    const unsigned char replace = SNAG_SESSION_REPLACE;
    relay_send_frame(competitor, SNAG_SESSION_RESERVE, &replace, 1u);
    relay_receive_frame(&relay, &listener, competitor, SNAG_SESSION_ERROR, &packet);
    assert(relay.peer == pair[0] && relay.input_pending && relay.generation == initial);
    assert(close(competitor) == 0);
    assert(close(pair[1]) == 0);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(relay.peer == -1 && relay.master == master);
    relay_status(&relay, &listener, dir, root, false);
    assert(tcflush(master, TCOFLUSH) == 0 && tcflush(slave, TCIFLUSH) == 0);

    /* Detached output does not fill a raw spool or close the engine's PTY. */
    unsigned char output[16384];
    memset(output, 'x', sizeof(output));
    size_t written = 0u;
    for (unsigned int i = 0u; i < 10000u && written < 1024u * 1024u; ++i) {
        n = write(slave, output, sizeof(output));
        assert(n >= 0 || errno == EAGAIN);
        if (n > 0) written += (size_t)n;
        enum snag_session_message event;
        assert(snag_session_relay_step(&relay, &listener, 0, &event) == 0 && !event);
        assert(relay.output.used == 0u);
    }
    assert(written >= 1024u * 1024u);

    int client = relay_reserve(&relay, &listener, dir, root);
    relay_status(&relay, &listener, dir, root, false);
    uint64_t next = relay.generation;
    assert(next != initial);
    competitor = snag_session_endpoint_connect(dir, root);
    assert(competitor >= 0);
    relay_send_frame(competitor, SNAG_SESSION_RESERVE, NULL, 0u);
    relay_receive_frame(&relay, &listener, competitor, SNAG_SESSION_ERROR, &packet);
    assert(close(competitor) == 0 && relay.generation == next);
    const unsigned char geometry[] = {37u, 0u, 123u, 0u};
    relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
    relay_status(&relay, &listener, dir, root, false);
    struct winsize size;
    assert(ioctl(slave, TIOCGWINSZ, &size) == 0 && size.ws_row == 37 && size.ws_col == 123);
    assert(snag_session_relay_activate(&relay, initial, slave) < 0 && errno == ESTALE);
    assert(write(master, "keep-input", 10u) == 10);
    assert(write(slave, "old-cursor-bytes", 16u) == 16);
    assert(snag_session_relay_activate(&relay, next, slave) == 0);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
    /* Acceptance can precede the frontend's old-source drain. The destination
     * must not advertise a live attachment until the frontend binds to it. */
    assert(relay.phase == SNAG_SESSION_ACCEPTED && relay.handshake_deadline);
    assert(read(slave, input, sizeof(input)) == 10 && !memcmp(input, "keep-input", 10u));
    assert(write(slave, "fresh", 5u) == 5);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_OUTPUT, &packet);
    assert(snag_session_packet_length(&packet) == 5u);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "fresh", 5u));
    assert(relay.phase == SNAG_SESSION_ACCEPTED && relay.generation == next);
    relay_status(&relay, &listener, dir, root, false);
    assert(snag_session_packet_set(&packet, SNAG_SESSION_BOUND, NULL, 0u) == 0);
    for (size_t i = 0u; i < packet.used; ++i) {
        assert(write(client, packet.bytes + i, 1u) == 1);
        enum snag_session_message event;
        assert(snag_session_relay_step(&relay, &listener, 1, &event) == 0);
        assert(event == (i + 1u == packet.used ? SNAG_SESSION_BOUND : 0));
        assert(relay.phase == (event ? SNAG_SESSION_ATTACHED : SNAG_SESSION_ACCEPTED));
    }
    assert(!relay.handshake_deadline && relay.generation == next);
    relay_status(&relay, &listener, dir, root, true);
    packet = (struct snag_session_packet){0};
    assert(snag_session_packet_read(client, &packet) == 0);

    /* Job-control suspension parks the client, not the engine or its PTY.
     * Resume uses the same peer with a fresh generation and repaint barrier. */
    assert(snag_session_relay_control(&relay, SNAG_SESSION_SUSPEND, NULL, 0u) == 0);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_SUSPEND, &packet);
    assert(relay.phase == SNAG_SESSION_RESERVED && !relay.handshake_deadline && !relay.closing);
    relay_status(&relay, &listener, dir, root, true);
    assert(relay.generation != next);
    assert(write(slave, "hidden", 6u) == 6);
    enum snag_session_message suspended_event;
    assert(snag_session_relay_step(&relay, &listener, 100, &suspended_event) == 0);
    assert(!suspended_event && !relay.output.used);
    /* Bytes already accepted by the terminal client can still be in flight
     * when suspension arrives; drain them before the continuation handshake. */
    relay_send_frame(client, SNAG_SESSION_INPUT, "typeahead", 9u);
    n = -1;
    for (unsigned int i = 0u; i < 100u && n < 0; ++i) {
        assert(snag_session_relay_step(&relay, &listener, 1, &suspended_event) == 0);
        assert(!suspended_event && relay.phase == SNAG_SESSION_RESERVED);
        n = read(slave, input, sizeof(input));
        assert(n >= 0 || errno == EAGAIN);
    }
    assert(n == 9 && !memcmp(input, "typeahead", 9u));
    /* SIGWINCH can already have queued a resize when SUSPEND arrives. */
    relay_send_frame(client, SNAG_SESSION_RESIZE, geometry, sizeof(geometry));
    assert(snag_session_relay_step(&relay, &listener, 100, &suspended_event) == 0);
    assert(suspended_event == SNAG_SESSION_RESIZE && relay.phase == SNAG_SESSION_RESERVED);
    relay_send_frame(client, SNAG_SESSION_ERROR, "switch refused", 14u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_ERROR);
    assert(relay.phase == SNAG_SESSION_RESERVED && relay.event_length == 14u);
    relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
    assert(snag_session_relay_activate(&relay, next, slave) < 0 && errno == ESTALE);
    assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
    relay_send_frame(client, SNAG_SESSION_BOUND, NULL, 0u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_BOUND);
    assert(write(slave, "continued", 9u) == 9);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_OUTPUT, &packet);
    assert(snag_session_packet_length(&packet) == 9u);
    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "continued", 9u));

    /* Client detach and malformed control frames never become engine EOF. */
    relay_send_frame(client, SNAG_SESSION_DETACH, NULL, 0u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);
    assert(snag_session_relay_activate(&relay, next, slave) < 0 && errno == ESTALE);
    client = relay_reserve(&relay, &listener, dir, root);
    relay_send_frame(client, SNAG_SESSION_INPUT, "not-committed", 13u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);
    assert(read(slave, input, sizeof(input)) < 0 && errno == EAGAIN);
    client = relay_reserve(&relay, &listener, dir, root);
    relay_send_frame(client, SNAG_SESSION_RESIZE, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);
    client = relay_reserve(&relay, &listener, dir, root);
    relay.handshake_deadline = 1u;
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);

    /* Accepted destinations reject early input, malformed/repeated binding,
     * disconnects and stalled source drains without closing their engine. */
    for (unsigned int trial = 0u; trial < 5u; ++trial) {
        client = relay_reserve(&relay, &listener, dir, root);
        relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
        relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
        assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
        relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
        assert(relay.phase == SNAG_SESSION_ACCEPTED && relay.handshake_deadline);
        if (!trial)
            relay_send_frame(client, SNAG_SESSION_INPUT, "early", 5u);
        else if (trial == 1u)
            relay_send_frame(client, SNAG_SESSION_BOUND, "bad", 3u);
        else if (trial == 2u)
            assert(close(client) == 0);
        else if (trial == 3u)
            relay.handshake_deadline = 1u;
        else {
            relay_send_frame(client, SNAG_SESSION_BOUND, NULL, 0u);
            relay_wait_event(&relay, &listener, SNAG_SESSION_BOUND);
            relay_send_frame(client, SNAG_SESSION_BOUND, NULL, 0u);
        }
        relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
        if (trial != 2u) assert(close(client) == 0);
        assert(relay.peer == -1 && relay.master == master);
        assert(read(slave, input, sizeof(input)) < 0 && errno == EAGAIN);
    }

    /* A carried voice offer is prepared before READY, and BOUND supplies
     * its final mode. Source media release needs a matching explicit receipt. */
    for (unsigned int trial = 0u; trial < 8u; ++trial) {
        unsigned char request[SNAG_ID_HEX_LEN + SNAG_SESSION_VOICE_BYTES] = {0};
        memset(request, 'a', SNAG_ID_HEX_LEN);
        unsigned char *offer = request + SNAG_ID_HEX_LEN;
        memset(offer, 42, 16u);
        offer[SNAG_SESSION_VOICE_MODE] = trial == 3u ? 3u : SNAG_SESSION_VOICE_ON;
        client = relay_reserve(&relay, &listener, dir, root);
        relay_send_frame(
            client, SNAG_SESSION_OFFER, offer, SNAG_SESSION_VOICE_BYTES - (trial == 4u ? 1u : 0u));
        if (trial == 3u || trial == 4u) {
            relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
        } else {
            relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
            assert(
                relay.voice_offered && !memcmp(relay.voice_offer, offer, SNAG_SESSION_VOICE_BYTES));
            if (trial == 5u) {
                relay_send_frame(client, SNAG_SESSION_OFFER, offer, SNAG_SESSION_VOICE_BYTES);
                relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
            } else {
                relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
                relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
                relay.handshake_deadline = snag_session_clock_ms() + 1000u;
                assert(snag_session_relay_control(&relay, SNAG_SESSION_PROGRESS, NULL, 0u) == 0);
                relay_receive_frame(&relay, &listener, client, SNAG_SESSION_PROGRESS, &packet);
                assert(relay.handshake_deadline > snag_session_clock_ms() + 1000u);
                assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
                relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
                unsigned char mode = (unsigned char)trial;
                relay_send_frame(client, SNAG_SESSION_BOUND, &mode, trial == 6u ? 0u : 1u);
                if (trial >= 6u)
                    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
                else {
                    relay_wait_event(&relay, &listener, SNAG_SESSION_BOUND);
                    assert(relay.voice_offer[SNAG_SESSION_VOICE_MODE] == mode);
                    assert(snag_session_relay_control(
                               &relay, SNAG_SESSION_SWITCH, request, sizeof(request)) == 0);
                    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_SWITCH, &packet);
                    relay_send_frame(client, SNAG_SESSION_RELEASE, offer, 16u);
                    relay_wait_event(&relay, &listener, SNAG_SESSION_RELEASE);
                    assert(relay.phase == SNAG_SESSION_RELEASING);
                    assert(write(slave, "late source", 11u) == 11);
                    for (unsigned int i = 0u; i < 10u; ++i) {
                        enum snag_session_message event;
                        assert(snag_session_relay_step(&relay, &listener, 1, &event) == 0);
                        assert(!event);
                    }
                    packet = (struct snag_session_packet){0};
                    assert(snag_session_packet_read(client, &packet) == 0);
                    unsigned char released[17];
                    memcpy(released, offer, 16u);
                    released[16] = mode;
                    released[0] ^= 1u;
                    assert(snag_session_relay_control(
                               &relay, SNAG_SESSION_RELEASED, released, sizeof(released)) < 0 &&
                           errno == EINVAL);
                    released[0] ^= 1u;
                    assert(snag_session_relay_control(
                               &relay, SNAG_SESSION_RELEASED, released, sizeof(released)) == 0);
                    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
                    assert(snag_session_packet_read(client, &packet) == 1);
                    assert(snag_session_packet_type(&packet) == SNAG_SESSION_RELEASED);
                    assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, released, sizeof(released)));
                }
            }
        }
        assert(close(client) == 0 && relay.peer == -1 && !relay.voice_offered);
    }

    /* BOUND cannot overtake the destination's queued acceptance. */
    client = relay_reserve(&relay, &listener, dir, root);
    relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
    assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
    relay_send_frame(client, SNAG_SESSION_BOUND, NULL, 0u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);

    /* Old frontends and unreserved commands cannot acquire an attachment or
     * emit a synthetic detach notification for the UI. */
    for (unsigned int trial = 0u; trial < 3u; ++trial) {
        client = snag_session_endpoint_connect(dir, root);
        assert(client >= 0);
        uint64_t before_bad_request = relay.generation;
        enum snag_session_phase before_phase = relay.phase;
        if (trial < 2u) {
            assert(snag_session_packet_set(&packet, SNAG_SESSION_RESERVE, NULL, 0u) == 0);
            packet.bytes[2] = (unsigned char)(2u + trial);
            assert(snag_session_packet_write(client, &packet) == 1);
        } else
            relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
        bool rejected = false;
        packet = (struct snag_session_packet){0};
        for (unsigned int i = 0u; i < 1000u && !rejected; ++i) {
            enum snag_session_message bad_event;
            assert(snag_session_relay_step(&relay, &listener, 1, &bad_event) == 0 && !bad_event);
            rejected = snag_session_packet_read(client, &packet) < 0;
        }
        assert(rejected && relay.peer < 0 && relay.generation == before_bad_request);
        assert(relay.phase == before_phase && relay.master == master);
        assert(close(client) == 0);
    }
    /* Zero geometry cannot commit an otherwise valid reservation. */
    client = relay_reserve(&relay, &listener, dir, root);
    const unsigned char invalid_geometry[] = {0u, 0u, 80u, 0u};
    relay_send_frame(client, SNAG_SESSION_COMMIT, invalid_geometry, sizeof(invalid_geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);

    /* Reject an incompatible wire draft or invalid profile before resizing. */
    struct winsize before_profile, after_profile;
    assert(ioctl(slave, TIOCGWINSZ, &before_profile) == 0);
    struct snag_terminal_profile kept_profile = relay.profile;
    const unsigned char changed_geometry[] = {51u, 0u, 119u, 0u};
    struct snag_terminal_profile screen_profile = {.term = "screen", .sty = "123.fixture"};
    for (unsigned int trial = 0u; trial < 7u; ++trial) {
        client = relay_reserve(&relay, &listener, dir, root);
        assert(snag_session_commit_set(&packet, changed_geometry, &screen_profile) == 0);
        unsigned char *profile = packet.bytes + SNAG_SESSION_HEADER + 4u;
        if (trial < 2u)
            packet.bytes[2] = trial ? 2u : 1u;
        else if (trial == 2u) {
            assert(
                snag_session_packet_set(&packet, SNAG_SESSION_COMMIT, changed_geometry, 4u) == 0);
        } else if (trial < 5u) {
            memset(profile + (trial == 4u ? SNAG_TERMINAL_NAME_BYTES : 0u), 'x',
                SNAG_TERMINAL_NAME_BYTES);
        } else if (trial < 7u) {
            memset(profile, 0, SNAG_TERMINAL_NAME_BYTES);
            if (trial == 6u) memcpy(profile, "dumb", 4u);
        } else {
            memset(
                profile + (trial - 5u) * SNAG_TERMINAL_NAME_BYTES, 'x', SNAG_TERMINAL_NAME_BYTES);
        }
        assert(snag_session_packet_write(client, &packet) == 1);
        relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
        assert(close(client) == 0);
        assert(ioctl(slave, TIOCGWINSZ, &after_profile) == 0);
        assert(!memcmp(&before_profile, &after_profile, sizeof(before_profile)));
        assert(!memcmp(&kept_profile, &relay.profile, sizeof(kept_profile)));
    }

    /* A stalled frame drops only the client; the next attachment can recover. */
    client = relay_reserve(&relay, &listener, dir, root);
    relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
    assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
    assert(write(slave, "stalled", 7u) == 7);
    enum snag_session_message event;
    assert(snag_session_relay_step(&relay, &listener, 100, &event) == 0 && !event);
    assert(relay.output.used > 0u);
    relay.output_deadline = 1u;
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(close(client) == 0);
    client = relay_reserve(&relay, &listener, dir, root);
    relay_send_frame(client, SNAG_SESSION_COMMIT, geometry, sizeof(geometry));
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMIT);
    assert(snag_session_relay_activate(&relay, relay.generation, slave) == 0);
    relay_receive_frame(&relay, &listener, client, SNAG_SESSION_READY, &packet);
    assert(snag_session_relay_control(&relay, SNAG_SESSION_EXIT, "\0", 1u) == 0);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    packet = (struct snag_session_packet){0};
    assert(snag_session_packet_read(client, &packet) == 1);
    assert(snag_session_packet_type(&packet) == SNAG_SESSION_EXIT);
    assert(close(client) == 0);
    assert(close(slave) == 0);
    assert(snag_session_relay_step(&relay, &listener, 100, &event) == 1);
    snag_session_relay_close(&relay);
    snag_session_listener_close(&listener);
    assert(close(lock) == 0 && unlinkat(dir, "lock", 0) == 0);
    assert(close(dir) == 0 && rmdir(root) == 0);
    free(root);
}

static void
test_session_relay_replacement(void)
{
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp",
        "snag-replace-XXXXXX");
    assert(root && mkdtemp(root));
    int dir = open(root, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    int lock = snag_create_private_at(dir, "lock", true);
    assert(lock >= 0 && snag_lock_file(lock, false) == 0);
    struct snag_session_listener listener;
    assert(snag_session_listener_open(&listener, dir, root, lock) == 0);
    int master[2], pair[2];
    assert(pipe(master) == 0 && snag_session_stream_pair(pair) == 0);
    struct snag_session_relay relay;
    assert(snag_session_relay_init(&relay, master[0], pair[0]) == 0);
    uint64_t initial = relay.generation;
    struct snag_session_packet packet;
    int next = snag_session_endpoint_connect(dir, root);
    assert(next >= 0);
    relay_send_frame(next, SNAG_SESSION_RESERVE, NULL, 0u);
    relay_receive_frame(&relay, &listener, next, SNAG_SESSION_ERROR, &packet);
    assert(relay.peer == pair[0] && relay.generation == initial);
    assert(close(next) == 0);
    next = snag_session_endpoint_connect(dir, root);
    assert(next >= 0);
    const unsigned char replace = SNAG_SESSION_REPLACE;
    enum snag_session_message event;
    assert(snag_session_relay_step(&relay, &listener, 100, &event) == 0 && !event);
    assert(relay.reject >= 0);
    unsigned char reference[SNAG_SESSION_COMMAND_BYTES];
    memset(reference, 'a', sizeof(reference));
    relay_send_frame(pair[1], SNAG_SESSION_COMMAND, reference, sizeof(reference));
    relay_send_frame(next, SNAG_SESSION_RESERVE, &replace, 1u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_COMMAND);
    assert(relay.peer == pair[0] && relay.generation == initial && relay.command_reply);
    relay.command_admitted = true;
    relay_receive_frame(&relay, &listener, next, SNAG_SESSION_ERROR, &packet);
    relay_receive_frame(&relay, &listener, pair[1], SNAG_SESSION_COMMAND, &packet);
    assert(packet.bytes[SNAG_SESSION_HEADER + SNAG_SESSION_COMMAND_BYTES] == 1u);
    assert(close(next) == 0);
    next = snag_session_endpoint_connect(dir, root);
    assert(next >= 0);
    relay_send_frame(next, SNAG_SESSION_RESERVE, &replace, 1u);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    assert(relay.peer >= 0 && relay.generation == initial + 1u);
    assert(relay.master == master[0] && relay.phase == SNAG_SESSION_RESERVED);
    packet = (struct snag_session_packet){0};
    assert(snag_session_packet_read(pair[1], &packet) < 0);
    relay_receive_frame(&relay, &listener, next, SNAG_SESSION_READY, &packet);
    assert(close(pair[1]) == 0 && close(next) == 0);
    relay_wait_event(&relay, &listener, SNAG_SESSION_DETACH);
    uint64_t view;
    assert(snag_session_relay_view_reserve(&relay, &view) == 0);
    next = snag_session_endpoint_connect(dir, root);
    assert(next >= 0);
    relay_send_frame(next, SNAG_SESSION_RESERVE, &replace, 1u);
    relay_receive_frame(&relay, &listener, next, SNAG_SESSION_ERROR, &packet);
    assert(relay.view_reserved && relay.generation == view);
    assert(close(next) == 0);
    snag_session_relay_view_release(&relay, view);
    snag_session_relay_close(&relay);
    snag_session_listener_close(&listener);
    assert(close(master[1]) == 0 && close(lock) == 0);
    assert(unlinkat(dir, "lock", 0) == 0 && close(dir) == 0);
    assert(rmdir(root) == 0);
    free(root);
}

static void
test_session_relay_final_output(void)
{
    const enum snag_session_message controls[] = {SNAG_SESSION_DETACH, SNAG_SESSION_EXIT};
    for (size_t trial = 0u; trial < sizeof(controls) / sizeof(controls[0]); ++trial) {
        int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
        int slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC);
        assert(slave >= 0);
        int pair[2];
        assert(snag_session_stream_pair(pair) == 0);
        struct snag_session_relay relay;
        assert(snag_session_relay_init(&relay, master, pair[0]) == 0);
        assert(write(slave, "first", 5u) == 5);
        struct snag_session_packet packet = {0};
        uint64_t deadline = snag_monotonic_ms() + 1000u;
        int received;
        do {
            enum snag_session_message event;
            assert(snag_monotonic_ms() < deadline);
            assert(snag_session_relay_step(&relay, NULL, 1, &event) == 0 && !event);
            received = snag_session_packet_read(pair[1], &packet);
            assert(received >= 0);
        } while (!received);
        assert(snag_session_packet_type(&packet) == SNAG_SESSION_OUTPUT);
        assert(snag_session_packet_length(&packet) == 5u);

        /* The next bytes arrive while the first frame still awaits credit.
         * Its ACK poll cannot read the master: POLLIN was disabled on entry. */
        assert(write(slave, "tail", 4u) == 4);
        struct pollfd pending = {.fd = master, .events = POLLIN};
        assert(poll(&pending, 1u, 1000) == 1 && pending.revents & POLLIN);
        relay_ack_output(&relay, pair[1], 5u);
        unsigned char status = 0u;
        size_t length = controls[trial] == SNAG_SESSION_EXIT ? 1u : 0u;
        assert(snag_session_relay_control(&relay, controls[trial], &status, length) < 0);
        assert(errno == EAGAIN && !relay.closing);
        relay_receive_frame(&relay, NULL, pair[1], SNAG_SESSION_OUTPUT, &packet);
        assert(snag_session_packet_length(&packet) == 4u);
        assert(!memcmp(packet.bytes + SNAG_SESSION_HEADER, "tail", 4u));
        assert(snag_session_relay_control(&relay, controls[trial], &status, length) == 0);
        relay_wait_event(&relay, NULL, SNAG_SESSION_DETACH);
        packet = (struct snag_session_packet){0};
        assert(snag_session_packet_read(pair[1], &packet) == 1);
        assert(snag_session_packet_type(&packet) == controls[trial]);
        assert(close(pair[1]) == 0 && close(slave) == 0);
        snag_session_relay_close(&relay);
    }
}
#endif /* __linux__ && !_WIN32 */

static void
test_sockets(void)
{
    struct sockaddr_in address = {0};
#ifdef _WIN32
    int address_size = sizeof(address);
#else
    socklen_t address_size = sizeof(address);
#endif
    assert(snag_network_init() == 0);
#ifdef _WIN32
    SOCKET inherited = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, 0);
    DWORD inherited_flags;
    assert(inherited != INVALID_SOCKET);
    assert(SetHandleInformation((HANDLE)inherited, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
    assert(snag_socket_noinherit(inherited) == 0);
    assert(GetHandleInformation((HANDLE)inherited, &inherited_flags) &&
           !(inherited_flags & HANDLE_FLAG_INHERIT));
    assert(closesocket(inherited) == 0);
    assert(snag_socket_noinherit(SNAG_SOCKET_INVALID) < 0 && WSAGetLastError() == WSAENOTSOCK);
    struct addrinfo legacy_hints = {.ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
        .ai_protocol = IPPROTO_TCP,
        .ai_flags = AI_NUMERICHOST};
    struct addrinfo *legacy = NULL;
    assert(WspiapiLegacyGetAddrInfo("127.0.0.1", "8080", &legacy_hints, &legacy) == 0 && legacy);
    assert(legacy->ai_family == AF_INET && legacy->ai_socktype == SOCK_STREAM);
    assert(((struct sockaddr_in *)legacy->ai_addr)->sin_port == htons(8080u));
    WspiapiLegacyFreeAddrInfo(legacy);
    legacy_hints.ai_flags = AI_PASSIVE;
    assert(WspiapiLegacyGetAddrInfo(NULL, "80", &legacy_hints, &legacy) == 0 && legacy);
    assert(((struct sockaddr_in *)legacy->ai_addr)->sin_addr.s_addr == htonl(INADDR_ANY));
    WspiapiLegacyFreeAddrInfo(legacy);
    legacy_hints.ai_flags = 0;
    assert(WspiapiLegacyGetAddrInfo(NULL, "80", &legacy_hints, &legacy) == 0 && legacy);
    assert(((struct sockaddr_in *)legacy->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    WspiapiLegacyFreeAddrInfo(legacy);
    legacy_hints.ai_flags = AI_NUMERICHOST;
    assert(WspiapiLegacyGetAddrInfo("not-an-address", "80", &legacy_hints, &legacy) == EAI_NONAME &&
           !legacy);
    legacy_hints.ai_family = AF_INET6;
    assert(WspiapiLegacyGetAddrInfo("::1", "80", &legacy_hints, &legacy) == EAI_FAMILY && !legacy);
#endif
#if !defined(_WIN32) && defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    {
        int direct = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        assert(direct >= 0);
        int flags = fcntl(direct, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC));
        flags = fcntl(direct, F_GETFL);
        assert(flags >= 0 && (flags & O_NONBLOCK));
        assert(close(direct) == 0);
    }
#endif
    struct addrinfo hints = {0}, *addresses = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    assert(snag_socket_addresses("localhost", "80", &hints, &addresses) == 0 && addresses);
    for (struct addrinfo *item = addresses; item; item = item->ai_next) {
        if (item->ai_family == AF_INET)
            assert(
                ((struct sockaddr_in *)item->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
        else {
            assert(item->ai_family == AF_INET6);
            assert(IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)item->ai_addr)->sin6_addr));
        }
    }
    snag_socket_addresses_free(addresses);
    addresses = NULL;
    hints.ai_family = AF_INET6;
    hints.ai_flags = AI_NUMERICHOST;
    assert(snag_socket_addresses("::1", "80", &hints, &addresses) == 0 && addresses);
    assert(addresses->ai_family == AF_INET6 &&
           IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)addresses->ai_addr)->sin6_addr));
    snag_socket_addresses_free(addresses);
    snag_socket listener = snag_socket_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(listener != SNAG_SOCKET_INVALID);
    assert(snag_socket_reuse(listener) == 0);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(snag_socket_bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);
    assert(snag_socket_listen(listener, 2) == 0);
    snag_socket occupied = snag_socket_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(occupied != SNAG_SOCKET_INVALID && snag_socket_reuse(occupied) == 0);
    assert(snag_socket_bind(occupied, (struct sockaddr *)&address, sizeof(address)) < 0);
    assert(errno == EADDRINUSE || errno == EACCES);
    assert(snag_socket_close(occupied) == 0);
    assert(snag_socket_accept(listener) == SNAG_SOCKET_INVALID &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    snag_socket client = snag_socket_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(client != SNAG_SOCKET_INVALID);
    int rc = snag_socket_connect(client, (struct sockaddr *)&address, sizeof(address));
    assert(rc == 0 || (rc < 0 && errno == EINPROGRESS));
    snag_socket_event ready = {listener, SNAG_NET_READ, 0};
    assert(snag_socket_poll(&ready, 1u, 1000) == 1 && (ready.revents & SNAG_NET_READ));
    snag_socket server = snag_socket_accept(listener);
    assert(server != SNAG_SOCKET_INVALID);
    ready = (snag_socket_event){client, SNAG_NET_WRITE, 0};
    assert(snag_socket_poll(&ready, 1u, 1000) == 1 && snag_socket_connected(client) == 0);
    snag_socket_nodelay(client);
    const char bytes[] = {'a', '\r', '\n', '\0'};
    char received[sizeof(bytes)];
    assert(snag_socket_recv(server, received, sizeof(received)) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    assert(snag_socket_send(client, bytes, sizeof(bytes)) == sizeof(bytes));
    size_t total = 0;
    while (total < sizeof(bytes)) {
        ready = (snag_socket_event){server, SNAG_NET_READ, 0};
        assert(snag_socket_poll(&ready, 1u, 1000) == 1);
        ssize_t got = snag_socket_recv(server, received + total, sizeof(received) - total);
        assert(got > 0);
        total += (size_t)got;
    }
    assert(!memcmp(bytes, received, sizeof(bytes)));
    snag_socket_event many[80];
    for (size_t i = 0; i < 80u; ++i)
        many[i] = (snag_socket_event){SNAG_SOCKET_INVALID, SNAG_NET_READ, 0};
    many[79] = (snag_socket_event){client, SNAG_NET_WRITE, 0};
    assert(snag_socket_poll(many, 80u, 1000) == 1 && (many[79].revents & SNAG_NET_WRITE));
    assert(snag_socket_close(client) == 0);
    ready = (snag_socket_event){server, SNAG_NET_READ, 0};
    assert(snag_socket_poll(&ready, 1u, 1000) == 1);
    assert(snag_socket_recv(server, received, sizeof(received)) == 0);
    assert(snag_socket_close(server) == 0 && snag_socket_close(listener) == 0);
    snag_network_free();
}

static void
test_regex(void)
{
    static const struct {
        const char *pattern, *text;
        int flags;
        bool match;
    } cases[] = {{"^alpha", "Alpha beta", REG_ICASE, true}, {"^(ab|cd){2}$", "abcd", 0, true},
        {"^(ab|cd){2}$", "abcde", 0, false}, {"[[:digit:]]+", "value 42", 0, true},
        {"^.$", "\xc3\xa9", 0, true}, {"^.$", "\xf0\x9f\x98\x80", 0, true},
        {"^..$", "\xf0\x9f\x98\x80", 0, false}, {"^\xc3\x89$", "\xc3\xa9", REG_ICASE, true},
        {"^\xc3\xa9$", "\xc3\x89", REG_ICASE, true}, {"^\xce\xa9$", "\xcf\x89", REG_ICASE, true},
        {"^[[:alpha:]]+$", "\xc3\xa9", 0, true}, {"^[[:alpha:]]+$", "\xf0\x9f\x98\x80", 0, false}};
#if defined(_WIN32) || defined(SNAJPAGENT_STATIC_UTF8)
    /* The static engine is UTF-8 even when the legacy CRT is in the C locale. */
    assert(setlocale(LC_CTYPE, "C"));
#else
    assert(setlocale(LC_CTYPE, ""));
#endif
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        regex_t regex;
        assert(regcomp(&regex, cases[i].pattern, REG_EXTENDED | REG_NOSUB | cases[i].flags) == 0);
        int rc = regexec(&regex, cases[i].text, 0, NULL, 0);
        if (rc != (cases[i].match ? 0 : REG_NOMATCH)) {
            (void)fprintf(
                stderr, "regex case %zu: rc=%d expected match=%d\n", i, rc, cases[i].match);
            abort();
        }
        regfree(&regex);
    }
    regex_t invalid;
    char message[128];
    int rc = regcomp(&invalid, "[", REG_EXTENDED | REG_NOSUB);
    assert(rc != 0 && regerror(rc, &invalid, message, sizeof(message)) > 1u);
}

static void
test_path_join(void)
{
    assert(snag_path_root_len(NULL) == 0u);
    assert(snag_path_root_len("") == 0u);
    assert(snag_path_root_len("relative/file") == 0u);
#ifdef _WIN32
    assert(snag_path_root_len("C:/") == 3u);
    assert(snag_path_root_len("z:\\directory\\file") == 3u);
    assert(snag_path_root_len("C:") == 0u);
    assert(snag_path_root_len("C:relative") == 0u);
    assert(snag_path_root_len("\\rooted") == 0u);
    assert(snag_path_root_len("/rooted") == 0u);
    assert(snag_path_root_len("//server/share") == 14u);
    assert(snag_path_root_len("//server/share/file") == 15u);
    assert(snag_path_root_len("\\\\server\\share\\file") == 15u);
    assert(snag_path_root_len("//server") == 0u);
    assert(snag_path_root_len("//server/") == 0u);
    assert(snag_path_root_len("//server//share") == 0u);
    assert(snag_path_root_len("///server/share") == 0u);
    assert(snag_path_root_len("\\\\?\\C:\\file") == 0u);
    assert(snag_path_root_len("\\\\.\\pipe\\name") == 0u);
    char drive[] = "C:/one/two";
    assert(snag_path_ascend(drive) && !strcmp(drive, "C:/one"));
    assert(snag_path_ascend(drive) && !strcmp(drive, "C:/"));
    assert(!snag_path_ascend(drive) && !strcmp(drive, "C:/"));
    char unc[] = "//server/share/one";
    assert(snag_path_ascend(unc) && !strcmp(unc, "//server/share/"));
    assert(!snag_path_ascend(unc));
    char *drive_file = snag_path_join(drive, "file");
    assert(drive_file && !strcmp(drive_file, "C:/file"));
    free(drive_file);
#else
    assert(snag_path_root_len("/") == 1u);
    assert(snag_path_root_len("/directory/file") == 1u);
    assert(snag_path_root_len("//directory/file") == 1u);
    assert(snag_path_root_len("C:/file") == 0u);
    char path_to_root[] = "/one/two";
    assert(snag_path_ascend(path_to_root) && !strcmp(path_to_root, "/one"));
    assert(snag_path_ascend(path_to_root) && !strcmp(path_to_root, "/"));
    assert(!snag_path_ascend(path_to_root));
#endif
    const char *left[] = {"/", "/work", "/work/", ""};
    const char *expected[] = {"/file", "/work/file", "/work//file", "/file"};
    for (size_t i = 0u; i < sizeof(left) / sizeof(left[0]); ++i) {
        char *path = snag_path_join(left[i], "file");
        assert(path && strcmp(path, expected[i]) == 0);
        free(path);
    }
    char limit[SNAG_PATH_MAX_BYTES];
    memset(limit, 'x', sizeof(limit));
    limit[sizeof(limit) - 2u] = '\0';
    char *path = snag_path_join(limit, "x");
    assert(path && strlen(path) == SNAG_PATH_MAX_BYTES);
    free(path);
    limit[sizeof(limit) - 2u] = 'x';
    limit[sizeof(limit) - 1u] = '\0';
    assert(!snag_path_join(limit, "x") && errno == EOVERFLOW);
}

static void
test_irc_target_parse(void)
{
    static const struct {
        const char *text, *body;
        enum snag_irc_target_command command;
        uint32_t id;
    } cases[] = {{"hello", "", SNAG_IRC_TARGET_NONE, 0u}, {"/", "", SNAG_IRC_TARGET_NONE, 0u},
        {"//2 hi", "", SNAG_IRC_TARGET_NONE, 0u}, {"/topic x", "", SNAG_IRC_TARGET_NONE, 0u},
        {"/alligator", "", SNAG_IRC_TARGET_NONE, 0u}, {"/1", "", SNAG_IRC_TARGET_SELECT, 1u},
        {"/2 \t", "", SNAG_IRC_TARGET_SELECT, 2u}, {"/17 hi", "hi", SNAG_IRC_TARGET_SEND, 17u},
        {"/02 café\nnext", "café\nnext", SNAG_IRC_TARGET_SEND, 2u},
        {"/2 /all literal", "/all literal", SNAG_IRC_TARGET_SEND, 2u},
        {"/all hi", "hi", SNAG_IRC_TARGET_ALL, 0u}, {"/all\nhi", "hi", SNAG_IRC_TARGET_ALL, 0u},
        {"/4294967295 hi", "hi", SNAG_IRC_TARGET_SEND, UINT32_MAX},
        {"/0", "", SNAG_IRC_TARGET_INVALID, 0u}, {"/2oops", "", SNAG_IRC_TARGET_INVALID, 0u},
        {"/4294967296", "", SNAG_IRC_TARGET_INVALID, 0u},
        {"/999999999999999999999", "", SNAG_IRC_TARGET_INVALID, 0u},
        {"/all", "", SNAG_IRC_TARGET_INVALID, 0u}, {"/all \t", "", SNAG_IRC_TARGET_INVALID, 0u}};

    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        size_t body;
        uint32_t id;
        enum snag_irc_target_command command =
            snag_irc_target_parse(cases[i].text, strlen(cases[i].text), &id, &body);
        assert(command == cases[i].command);
        if (command > SNAG_IRC_TARGET_NONE) {
            assert(id == cases[i].id);
            assert(strcmp(cases[i].text + body, cases[i].body) == 0);
        }
    }
}

static void
test_wide_division(void)
{
#ifdef __SIZEOF_INT128__
    __extension__ typedef unsigned __int128 wide_uint;
    volatile wide_uint dividend = ((wide_uint)1u << 100) + 12345u;
    volatile wide_uint divisor = ((wide_uint)1u << 64) + 7u;
    assert(dividend / divisor == UINT64_C(68719476735));
    assert(dividend % divisor == UINT64_C(0xffffff9000003040));
    dividend = ((wide_uint)UINT64_C(0xabcdef0123456789) << 64) | UINT64_C(0xfedcba9876543210);
    divisor = UINT64_C(0xfffffffffffffff1);
    assert(dividend / divisor == UINT64_C(0xabcdef0123456794));
    assert(dividend % divisor == UINT64_C(0x0fedbba9876543bc));
#endif
}

struct encoder_output {
    unsigned char bytes[8192];
    size_t len, calls, largest;
    bool reject;
};

static int
encoder_sink(void *opaque, const unsigned char *bytes, size_t size)
{
    struct encoder_output *out = opaque;
    ++out->calls;
    if (size > out->largest) out->largest = size;
    if (out->reject) return -1;
    assert(size <= sizeof(out->bytes) - out->len);
    memcpy(out->bytes + out->len, bytes, size);
    out->len += size;
    return 0;
}

static void
test_streaming_base64(void)
{
    static const char *const raw[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    static const char *const expected[] = {
        "", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    for (size_t i = 0; i < sizeof(raw) / sizeof(raw[0]); ++i)
        for (size_t split = 0; split <= strlen(raw[i]); ++split) {
            struct snag_base64_stream stream = {0};
            struct encoder_output out = {0};
            assert(snag_base64_write(&stream, raw[i], split, encoder_sink, &out) == 0);
            assert(snag_base64_write(
                       &stream, raw[i] + split, strlen(raw[i]) - split, encoder_sink, &out) == 0);
            assert(snag_base64_finish(&stream, encoder_sink, &out) == 0);
            assert(out.len == strlen(expected[i]) && !memcmp(out.bytes, expected[i], out.len));
            size_t calls = out.calls;
            assert(snag_base64_finish(&stream, encoder_sink, &out) < 0);
            assert(snag_base64_write(&stream, raw[i], strlen(raw[i]), encoder_sink, &out) < 0);
            assert(out.calls == calls);
        }
    unsigned char raw_bytes[4097];
    for (size_t i = 0; i < sizeof(raw_bytes); ++i) raw_bytes[i] = (unsigned char)i;
    for (size_t chunk = 1; chunk <= 1024u; chunk *= 2u) {
        struct snag_base64_stream stream = {0};
        struct encoder_output out = {0};
        struct snag_buf decoded;
        for (size_t offset = 0; offset < sizeof(raw_bytes);) {
            size_t take = sizeof(raw_bytes) - offset;
            if (take > chunk) take = chunk;
            assert(snag_base64_write(&stream, raw_bytes + offset, take, encoder_sink, &out) == 0);
            offset += take;
        }
        assert(snag_base64_finish(&stream, encoder_sink, &out) == 0);
        assert(out.largest <= 256u && sizeof(stream) <= 8u);
        out.bytes[out.len] = 0;
        snag_buf_init(&decoded, sizeof(raw_bytes));
        assert(snag_base64_decode(&decoded, (char *)out.bytes) == 0);
        assert(decoded.len == sizeof(raw_bytes) && !memcmp(decoded.data, raw_bytes, decoded.len));
        snag_buf_free(&decoded);
    }
    for (unsigned int final = 0; final < 2u; ++final) {
        struct snag_base64_stream stream = {0};
        struct encoder_output out = {.reject = true};
        if (final) {
            assert(snag_base64_write(&stream, "f", 1u, encoder_sink, &out) == 0);
            assert(snag_base64_finish(&stream, encoder_sink, &out) < 0);
        } else
            assert(snag_base64_write(&stream, "foo", 3u, encoder_sink, &out) < 0);
        assert(stream.failed && out.calls == 1u);
        out.reject = false;
        assert(snag_base64_write(&stream, "foo", 3u, encoder_sink, &out) < 0);
        assert(snag_base64_finish(&stream, encoder_sink, &out) < 0);
        assert(out.calls == 1u);
    }
}

static void
test_pcm(void)
{
    struct snag_pcm ring;
    int16_t memory[8], input[16], out[16];
    for (int i = 0; i < 16; ++i) input[i] = (int16_t)(i + 1);
    assert(snag_pcm_init(&ring, memory, 7u) < 0);
    assert(snag_pcm_init(&ring, memory, 8u) == 0);
    assert(snag_pcm_write(&ring, input, 10u) == 8u && snag_pcm_available(&ring) == 8u);
    assert(snag_pcm_read(&ring, out, 3u) == 3u && !memcmp(out, input, 6u));
    assert(snag_pcm_write(&ring, input + 8, 3u) == 3u);
    assert(snag_pcm_read(&ring, out, 8u) == 8u && !memcmp(out, input + 3, 16u));
    atomic_store(&ring.read, UINT32_MAX - 3u);
    atomic_store(&ring.written, UINT32_MAX - 3u);
    assert(snag_pcm_write(&ring, input, 8u) == 8u);
    assert(snag_pcm_read(&ring, out, 8u) == 8u && !memcmp(out, input, 16u));
    assert(snag_pcm_write(&ring, input, 4u) == 4u);
    snag_pcm_flush(&ring);
    assert(snag_pcm_write(&ring, input + 4u, 3u) == 3u);
    assert(snag_pcm_read(&ring, out, 8u) == 3u && !memcmp(out, input + 4u, 6u));
    /* An ancient flush must not become active after cursor half-wrap. */
    atomic_store(&ring.read, 0x80000010u);
    atomic_store(&ring.written, 0x80000010u);
    assert(snag_pcm_write(&ring, input, 8u) == 8u);
    assert(snag_pcm_read(&ring, out, 8u) == 8u && !memcmp(out, input, 16u));
    assert(snag_pcm_write(&ring, input, 6u) == 6u);
    snag_pcm_discard(&ring);
    assert(snag_pcm_available(&ring) == 0u);

    /* Deterministic playback timing: two samples stand for one 20 ms chunk.
     * Storage stays fixed while the consumer adjusts its prefill target. */
    struct snag_pcm_playout p;
    int16_t storage[32], stream[64], played[64];
    for (int i = 0; i < 64; ++i) stream[i] = (int16_t)(i + 1);
    assert(snag_pcm_init(&ring, storage, 32u) == 0);
    snag_pcm_playout_init(&p, 2u);
    assert(p.target == 6u && p.maximum == 20u);
    for (unsigned i = 0; i < 8u; ++i) assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(!atomic_load(&p.gaps) && !p.clean);
    assert(snag_pcm_write(&ring, stream, 2u) == 2u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(snag_pcm_write(&ring, stream + 2u, 4u) == 4u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 2u && !memcmp(played, stream, 4u));
    assert(snag_pcm_playout_read(&p, &ring, played, 4u) == 4u && !memcmp(played, stream + 2u, 8u));
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(!atomic_load(&p.gaps)); /* could still be delayed EOF */
    assert(snag_pcm_write(&ring, stream + 6u, 2u) == 2u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(p.target == 8u && atomic_load(&p.gaps) == 1u);
    assert(snag_pcm_write(&ring, stream + 8u, 6u) == 6u);
    assert(snag_pcm_playout_read(&p, &ring, played, 8u) == 8u && !memcmp(played, stream + 6u, 16u));
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0 && p.target == 8u);
    for (unsigned i = 0; i < 8u; ++i) {
        assert(snag_pcm_write(&ring, stream, 1u) == 1u);
        snag_pcm_playout_end(&p, &ring); /* one-sample reply drains immediately */
        assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 1u && played[0] == stream[0]);
        assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    }
    assert(p.target == 6u && atomic_load(&p.gaps) == 1u);
    /* Late EOF after an empty callback does not inflate the target. */
    assert(snag_pcm_write(&ring, stream, 6u) == 6u);
    assert(snag_pcm_playout_read(&p, &ring, played, 6u) == 6u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0 && atomic_load(&p.gaps) == 1u);
    /* One sustained shortage raises prefill by its actual size, still with a bounded wait. */
    assert(snag_pcm_write(&ring, stream, 6u) == 6u);
    assert(snag_pcm_playout_read(&p, &ring, played, 6u) == 6u);
    for (unsigned i = 0; i < 5u; ++i) assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(snag_pcm_write(&ring, stream + 6u, 8u) == 8u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(p.target == 16u && atomic_load(&p.gaps) == 2u);
    assert(snag_pcm_write(&ring, stream + 14u, 8u) == 8u);
    assert(snag_pcm_playout_read(&p, &ring, played, 16u) == 16u);
    assert(!memcmp(played, stream + 6u, 32u));
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    /* Cancel a prefill, then drain only the new generation's short reply. */
    assert(snag_pcm_write(&ring, stream, 2u) == 2u);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    snag_pcm_flush(&ring);
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_write(&ring, stream + 20u, 1u) == 1u);
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 1u && played[0] == stream[20]);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    /* Repeated real starvation stops growing at the delay budget. */
    for (unsigned i = 0; i < 16u; ++i) {
        assert(snag_pcm_write(&ring, stream, 20u) == 20u);
        assert(snag_pcm_playout_read(&p, &ring, played, 21u) == 20u);
        assert(!memcmp(played, stream, 40u));
    }
    assert(p.target == p.maximum && ring.capacity == 32u && ring.samples == storage);
    snag_pcm_playout_end(&p, &ring);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    /* A slow producer cannot hold a small prefix indefinitely. */
    assert(snag_pcm_write(&ring, stream, 1u) == 1u);
    for (unsigned i = 0; i < 10u; ++i) assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 0);
    assert(snag_pcm_playout_read(&p, &ring, played, 2u) == 1u);
}

#if defined(__APPLE__) && SNAJPAGENT_OFFICE
static void
test_office_memory(void)
{
    char *root = snag_path_join(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp",
        "snag-office-memory-XXXXXX");
    assert(root && mkdtemp(root));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char error[256];
        assert(chdir(root) == 0 && snag_office_worker_limits(root, error, sizeof(error)) == 0);
        size_t bytes = (size_t)2176u << 20;
        volatile unsigned char *memory = malloc(bytes);
        assert(memory);
        for (size_t i = 0; i < bytes; i += 4096u) memory[i] = (unsigned char)(i / 4096u);
        assert(snag_sleep_ms(1000u) == 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(rmdir(root) == 0);
    free(root);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 125);
}
#endif

static int
run_base(int argc, char **argv)
{
#if defined(__APPLE__) && SNAJPAGENT_OFFICE
    test_office_memory();
    if (argc == 2 && !strcmp(argv[1], "--office-memory")) return 0;
#endif
#ifdef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--windows-pipe-input")) {
        test_pipe_input_wait();
        puts("test_windows_pipe_input: ok");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--direct-argv-limits")) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        assert(QueryInformationJobObject(
            NULL, JobObjectExtendedLimitInformation, &limits, sizeof(limits), NULL));
        DWORD flags = JOB_OBJECT_LIMIT_JOB_MEMORY | JOB_OBJECT_LIMIT_JOB_TIME;
        assert((limits.BasicLimitInformation.LimitFlags & flags) == flags);
        assert(limits.JobMemoryLimit == ((SIZE_T)2u << 30));
        assert(limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart == 60ll * 10000000ll);
#if SNAJPAGENT_OFFICE
        assert(_wputenv(L"SNAJPAGENT_OFFICE_SECRET=must disappear") == 0);
        char error[256];
        assert(snag_office_worker_limits(argv[2], error, sizeof(error)) == 0);
        assert(
            !getenv("SNAJPAGENT_OFFICE_SECRET") && !snag_environment("SNAJPAGENT_OFFICE_SECRET"));
        char *home = snag_environment("HOME"), *plugin = snag_environment("SAL_USE_VCLPLUGIN");
        assert(home && !strcmp(home, argv[2]) && plugin && !strcmp(plugin, "svp"));
        free(home);
        free(plugin);
        assert(snag_office_confine(argv[2], argv[2], argv[2], error, sizeof(error)) == 1);
        assert(strstr(error, "confinement unavailable") && !strstr(error, "syscalls denied"));
#endif
        return 0;
    }
#endif
    test_wide_division();
#ifdef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--console-keys")) {
        struct snag_term_host host = {0};
        assert(snag_term_input_capture(&host) == 0);
        assert(snag_term_input_raw(&host, true) == 0);
        assert(snag_term_input_flush(&host) == 0);
        test_console_keys(&host);
        assert(snag_term_input_restore(&host, true) == 0);
        (void)puts("test_console_keys: ok");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--standard-console-creation")) {
        test_standard_console_creation();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--console-capability")) {
        HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode;
        assert(GetConsoleMode(output, &mode));
        BOOL supported = SetConsoleMode(
            output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN);
        DWORD error = supported ? ERROR_SUCCESS : GetLastError();
        if (supported) assert(SetConsoleMode(output, mode));
        (void)printf("console VT supported=%u error=%lu original-mode=%lu\n",
            (unsigned int)supported, (unsigned long)error, (unsigned long)mode);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--broker-orphan"))
        return broker_orphan_child(argv[2], false, false, false);
    if (argc == 3 && !strcmp(argv[1], "--spawn-orphan"))
        return broker_orphan_child(argv[2], true, false, false);
    if (argc == 3 && !strcmp(argv[1], "--input-orphan"))
        return broker_orphan_child(argv[2], false, true, false);
#ifdef SNAG_LEGACY_PTY
    if (argc == 3 && !strcmp(argv[1], "--pty-orphan"))
        return broker_orphan_child(argv[2], true, false, true);
#endif
    if (argc == 3 && !strcmp(argv[1], "--quote-probe")) {
        char *expected = snag_environment("SNAJPAGENT_QUOTE_EXPECT");
        if (!expected || strcmp(argv[2], expected + 1u)) {
            (void)fprintf(stderr, "quote actual=[%s] expected=[%s]\n", argv[2],
                expected ? expected : "missing");
            return 1;
        }
        free(expected);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "-c")) return native_process_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--editor-test-child")) return editor_test_child();
    if (argc == 3 && !strcmp(argv[1], "--editor-test-fail")) return 7;
    if (argc == 1) {
        WCHAR program[32768], command[32768];
        DWORD size = GetModuleFileNameW(NULL, program, 32768u);
        assert(size && size < 32768u);
        assert(swprintf(command, 32768u, L"\"%ls\" --console-test-child", program) > 0);
        STARTUPINFOW startup = {.cb = sizeof(startup)};
        PROCESS_INFORMATION child;
        /* Generated control events must never interrupt the parent shell. */
        assert(CreateProcessW(program, command, NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP, NULL,
            NULL, &startup, &child));
        assert(CloseHandle(child.hThread));
        assert(WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0);
        DWORD status;
        assert(GetExitCodeProcess(child.hProcess, &status) && CloseHandle(child.hProcess));
        return (int)status;
    }
    assert(argc == 2 && !strcmp(argv[1], "--console-test-child"));
#else
    (void)argc;
    (void)argv;
#endif
#ifdef SNAJPAGENT_STATIC_UTF8
    const uint32_t wide_text[] = {'A', 0x1f600u, 0};
    assert(u32_strlen(wide_text) == 2u && u32_strlen(wide_text + 2u) == 0u);
#endif
    char formatted[48];
    assert(snprintf(formatted, sizeof(formatted), "%zu/%td/%ju", (size_t)17, (ptrdiff_t)-3,
               (uintmax_t)4294967296ULL) == 16);
    assert(strcmp(formatted, "17/-3/4294967296") == 0);
    FILE *format_file = test_tmpfile();
    assert(format_file && fprintf(format_file, "%zu/%td/%ju", (size_t)17, (ptrdiff_t)-3,
                              (uintmax_t)4294967296ULL) == 16);
    assert(fflush(format_file) == 0 && fseek(format_file, 0, SEEK_SET) == 0);
    memset(formatted, 0, sizeof(formatted));
    assert(fread(formatted, 1, sizeof(formatted), format_file) == 16);
    assert(strcmp(formatted, "17/-3/4294967296") == 0 && fclose(format_file) == 0);
    struct snag_buf format_buf;
    snag_buf_init(&format_buf, 64u);
    assert(snag_buf_printf(&format_buf, "%zu/%td/%ju", (size_t)17, (ptrdiff_t)-3,
               (uintmax_t)4294967296ULL) == 0);
    assert(format_buf.len == 16 && !memcmp(format_buf.data, formatted, 16));
    snag_buf_free(&format_buf);
    char failure[8];
    assert(snag_errorf(failure, sizeof(failure), "%s %u", "bad", 3u) == -1);
    assert(strcmp(failure, "bad 3") == 0);
    assert(snag_errorf(failure, sizeof(failure), "%s", "too long a message") == -1);
    assert(strcmp(failure, "too lon") == 0);
    errno = EDOM;
    assert(snag_errorf(NULL, 0u, "unretained") == -1 && errno == EDOM);
    assert(snag_errno(ENOENT) == -1 && errno == ENOENT);
    assert(snag_errno(EIO) == -1 && errno == EIO);
    assert(snag_fail(failure, sizeof(failure), EINVAL, "%s %u", "bad", 3u) == -1);
    assert(errno == EINVAL && strcmp(failure, "bad 3") == 0);
    assert(snag_fail(failure, sizeof(failure), EIO, "%s", "too long a message") == -1);
    assert(errno == EIO && strcmp(failure, "too lon") == 0);
    assert(snag_fail(NULL, 0u, EOVERFLOW, "unretained") == -1 && errno == EOVERFLOW);
    assert(snag_string_in("alpha", "alpha beta"));
    assert(snag_string_in("beta", "alpha beta"));
    assert(snag_string_in("β", " alpha  β "));
    assert(!snag_string_in(NULL, "alpha"));
    assert(!snag_string_in("", "alpha"));
    assert(!snag_string_in("alpha", ""));
    assert(!snag_string_in("Alpha", "alpha beta"));
    assert(!snag_string_in("alph", "alpha beta"));
    assert(!snag_string_in("alpha beta", "alpha beta"));
    assert(!snag_string_in(" ", "  "));
    assert(snag_irc_nick_mentioned("@ALICE: hi", "alice"));
    assert(snag_irc_nick_mentioned("{op}: hi", "[OP]"));
    assert(snag_irc_nick_mentioned("hello alice", "alice"));
    assert(!snag_irc_nick_mentioned("hello", ""));
    assert(!snag_irc_nick_mentioned("malice alice2 alice-other", "alice"));
    assert(!snag_irc_nick_mentioned("éalice aliceé", "alice"));
    assert(!snag_irc_nick_mentioned("alice", "alice2"));
    char digest[SNAG_SHA256_HEX_LEN + 1u];
    char id[SNAG_ID_HEX_LEN + 1u];
    static const unsigned char valid[] = "A\xe2\x82\xac\xf0\x9f\x98\x80";
    static const unsigned char invalid[] = {0xc0u, 0x80u};

    snag_sha256_hex("", 0u, digest);
    assert(strcmp(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    snag_sha256_hex("abc", 3u, digest);
    assert(strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    {
        unsigned char input[1024];
        static const size_t chunks[] = {1u, 3u, 63u, 64u, 65u, 127u, 257u, 1024u};
        static const char expected[] =
            "785b0751fc2c53dc14a4ce3d800e69ef9ce1009eb327ccf458afe09c242c26c9";
        struct snag_sha256 hash;
        for (size_t i = 0u; i < sizeof(input); ++i) input[i] = (unsigned char)i;
        for (size_t i = 0u; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
            snag_sha256_init(&hash);
            for (size_t offset = 0u; offset < sizeof(input);) {
                size_t take = sizeof(input) - offset;
                if (take > chunks[i]) take = chunks[i];
                snag_sha256_update(&hash, input + offset, take);
                offset += take;
            }
            snag_sha256_final_hex(&hash, digest);
            assert(!strcmp(digest, expected));
        }
        snag_sha256_init(&hash);
        memset(hash.block, 0x5a, sizeof(hash.block));
        snag_sha256_update(&hash, input, sizeof(input));
        /* Whole input blocks are consumed in place, never staged in scratch. */
        for (size_t i = 0u; i < sizeof(hash.block); ++i) assert(hash.block[i] == 0x5a);
        snag_sha256_final_hex(&hash, digest);
        assert(!strcmp(digest, expected));
    }
    assert(snag_utf8_valid(valid, sizeof(valid) - 1u, true));
    assert(!snag_utf8_valid(invalid, sizeof(invalid), true));
    assert(!snag_utf8_valid((const unsigned char *)"a\0b", 3u, true));
    const char bounded_text[] = {'a', 'b'};
    assert(!snag_text_valid(bounded_text, 0u, 1u));
    assert(!snag_text_valid(bounded_text, 0u, 0u));
    assert(snag_text_valid("", 0u, 0u));
    assert(!snag_text_valid("", 1u, 4u));
    assert(!snag_text_valid(NULL, 0u, SIZE_MAX));
    assert(snag_text_valid("café", 5u, 5u));
    assert(!snag_text_valid("café", 0u, 4u));
    assert(!snag_text_valid("café", 6u, 7u));
    assert(!snag_text_valid("café", 6u, 5u));
    assert(snag_text_valid("a\n\t", 0u, SIZE_MAX));
    assert(!snag_text_valid("\xff", 0u, SIZE_MAX));
    assert(!snag_text_valid("\xe2\x82", 0u, 2u));
    {
        uint32_t cp = 42u;
        const unsigned char *text = (const unsigned char *)"\xf4\x8f\xbf\xbf";
        assert(snag_utf8_decode(NULL, 0u, &cp) == 0u && cp == 42u);
        assert(snag_utf8_decode(text, 4u, &cp) == 4u && cp == 0x10ffffu);
        assert(snag_utf8_decode(text, 3u, &cp) == 0u);
        assert(!snag_utf8_valid((const unsigned char *)"\xf4\x90\x80\x80", 4u, true));
        assert(!snag_utf8_valid((const unsigned char *)"\xed\xa0\x80", 3u, true));
        assert(!snag_utf8_valid((const unsigned char *)"\xe0\x80\x80", 3u, true));
        assert(!snag_utf8_valid((const unsigned char *)"\xf0\x80\x80\x80", 4u, true));
        assert(snag_utf8_decode((const unsigned char *)"", 1u, &cp) == 1u && cp == 0u);
        assert(snag_utf8_valid((const unsigned char *)"a\0b", 3u, false));
    }
    assert(snag_random_id(id) == 0);
    assert(snag_hex_is_lower(id, SNAG_ID_HEX_LEN));

    struct snag_buf buf = {.max = 4u};
    assert(snag_buf_append(&buf, "abcd", 4u) == 0);
    errno = 0;
    assert(snag_buf_putc(&buf, 'e') < 0 && errno == EOVERFLOW);
    snag_buf_free(&buf);
    FILE *file = test_tmpfile();
    assert(file && fwrite("b\0c", 1u, 3u, file) == 3u && fflush(file) == 0);
    assert(fseek(file, 0, SEEK_SET) == 0);
    snag_buf_init(&buf, 4u);
    assert(snag_buf_putc(&buf, 'a') == 0);
    assert(snag_buf_read(&buf, fileno(file)) == 0);
    assert(buf.len == 4u && !memcmp(buf.data, "ab\0c", 4u));
    assert(snag_buf_read(&buf, fileno(file)) == 0 && buf.len == 4u);
    assert(fseek(file, 0, SEEK_SET) == 0);
    assert(snag_buf_read(&buf, fileno(file)) == -2 && errno == EOVERFLOW);
    assert(buf.len == 4u && !memcmp(buf.data, "ab\0c", 4u));
    assert(snag_buf_read(&buf, -1) == -1 && errno == EBADF);
    assert(fclose(file) == 0);
    snag_buf_free(&buf);
    {
        uint64_t count;
        const char *const invalid[] = {
            "", "  ", "-1", "+2", "1.5", "2 3", "#2", "999999999999999999999999999999x"};
        assert(snag_parse_count("0", &count) == 0 && count == 0u);
        assert(snag_parse_count("  00101\t", &count) == 0 && count == 101u);
        assert(snag_parse_count("4294967296", &count) == 0 && count == UINT64_C(4294967296));
        assert(snag_parse_count("18446744073709551615", &count) == 0 && count == UINT64_MAX);
        assert(
            snag_parse_count("999999999999999999999999999999", &count) == 0 && count == UINT64_MAX);
        for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
            assert(snag_parse_count(invalid[i], &count) < 0);
    }
    test_streaming_base64();
    test_pcm();
    test_irc_target_parse();
    test_path_join();
    test_platform();
    test_file_change_precision();
    test_realpath();
    test_private_directory();
    test_regex();
    test_wakeup();
    test_memory_primitives();
    test_thread_local();
    test_sockets();
    test_term_modes_pending_output();
    test_session_transport();
#if defined(__linux__) && !defined(_WIN32)
    test_session_relay();
    test_session_relay_replacement();
    test_session_relay_final_output();
    test_session_client();
    test_session_voice_client();
    test_session_process();
    test_session_terminal();
    test_raw_pty_empty_read();
#endif
    test_input_mode();
#ifdef _WIN32
    test_pipe_input_wait();
    test_windows_privacy();
#endif
    puts("test_base: ok");
    return 0;
}

#ifdef _WIN32
int
wmain(int argc, wchar_t **wide)
{
    int internal = snag_output_broker_main(argc, wide);
    if (internal >= 0) return internal;
    char **argv = snag_wide_arguments(argc, wide);
    assert(argv);
    int rc = run_base(argc, argv);
    snag_arguments_free(argv);
    return rc;
}
#else
static void
test_rate_math(void)
{
    assert(snag_rate_microtokens_per_second(0u, 1000u) == 0u);
    assert(snag_rate_microtokens_per_second(10u, 0u) == 0u);
    assert(snag_rate_microtokens_per_second(10u, 1000u) == 10000000u);
    assert(snag_rate_microtokens_per_second(1u, 2000u) == 500000u);
    assert(snag_rate_microtokens_per_second(3u, 1000u) == 3000000u);
    assert(snag_rate_microtokens_per_second(UINT64_MAX, 1u) == UINT64_MAX);
    {
        char out[24];
        snag_format_count(out, sizeof(out), 0u);
        assert(!strcmp(out, "0"));
        snag_format_count(out, sizeof(out), 999u);
        assert(!strcmp(out, "999"));
        snag_format_count(out, sizeof(out), 1000u);
        assert(!strcmp(out, "1.0k"));
        snag_format_count(out, sizeof(out), 15104u);
        assert(!strcmp(out, "15.1k"));
        snag_format_count(out, sizeof(out), 807384372u);
        assert(!strcmp(out, "807.4M"));
        snag_format_count(out, sizeof(out), 1500000000u);
        assert(!strcmp(out, "1.5G"));
        snag_format_count(out, sizeof(out), 4823276u);
        assert(!strcmp(out, "4.8M"));
    }
}

int
main(int argc, char **argv)
{
    test_rate_math();
    return run_base(argc, argv);
}
#endif
