/* SPDX-License-Identifier: GPL-2.0-only */
#if defined(SNAJPAGENT_LEGACY_LINUX_CLOCK) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "base.h"
#include "fs.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif
#if defined(SNAJPAGENT_STATIC_UTF8) || defined(__ANDROID__)
#include <uniwidth.h>
#endif

uint64_t
snag_session_clock_ms(void)
{
#if defined(__APPLE__)
    /* Darwin CLOCK_MONOTONIC includes sleep. A local peer cannot make progress
     * while asleep, so session transport deadlines use Mach uptime. */
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale) != 0 || !scale.denom) return 0;
    uint64_t ticks = mach_absolute_time(), quotient = ticks / scale.denom;
    uint64_t fraction = (ticks % scale.denom) * scale.numer / scale.denom;
    fraction = ((quotient % 1000000u) * scale.numer + fraction) / 1000000u;
    uint64_t whole = quotient / 1000000u;
    if (scale.numer && whole > (UINT64_MAX - fraction) / scale.numer) return UINT64_MAX;
    return whole * scale.numer + fraction;
#else
    return snag_monotonic_ms();
#endif
}

bool
snag_file_unchanged(const snag_file_info *before, const snag_file_info *after)
{
    if (before->st_dev != after->st_dev || before->st_ino != after->st_ino ||
        before->st_size != after->st_size || before->st_mode != after->st_mode ||
        before->st_mtime != after->st_mtime)
        return false;
#ifdef _WIN32
    return before->mtime_nsec == after->mtime_nsec;
#else
    if (before->st_ctime != after->st_ctime) return false;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    return before->st_mtimespec.tv_nsec == after->st_mtimespec.tv_nsec &&
           before->st_ctimespec.tv_nsec == after->st_ctimespec.tv_nsec;
#else
    return before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
           before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
#endif
#endif
}

void
snag_environment_entries_free(char **entries)
{
    if (!entries) return;
    for (size_t i = 0; entries[i]; ++i) {
        size_t size = strlen(entries[i]);
        volatile char *p = entries[i];
        for (size_t j = 0; j < size; ++j) p[j] = 0;
        free(entries[i]);
    }
    free(entries);
}

int
snag_terminal_profile_capture(struct snag_terminal_profile *profile)
{
    const char *term = getenv("TERM"), *sty = getenv("STY");
    const char *tmux = getenv("TMUX");
    const char *pane = getenv("TMUX_PANE");
    memset(profile, 0, sizeof(*profile));
    if ((term && strlen(term) >= sizeof(profile->term)) ||
        (sty && strlen(sty) >= sizeof(profile->sty)) ||
        (tmux && strlen(tmux) >= sizeof(profile->tmux)) ||
        (pane && strlen(pane) >= sizeof(profile->pane)))
        return snag_errno(ENAMETOOLONG);
    if (term) memcpy(profile->term, term, strlen(term));
    if (sty) memcpy(profile->sty, sty, strlen(sty));
    if (tmux) memcpy(profile->tmux, tmux, strlen(tmux));
    if (pane) memcpy(profile->pane, pane, strlen(pane));
    return 0;
}

bool
snag_terminal_profile_ansi(const struct snag_terminal_profile *profile)
{
    return memchr(profile->term, 0, sizeof(profile->term)) &&
           memchr(profile->tmux, 0, sizeof(profile->tmux)) &&
           memchr(profile->pane, 0, sizeof(profile->pane)) &&
           memchr(profile->sty, 0, sizeof(profile->sty)) && profile->term[0] &&
           strcmp(profile->term, "dumb");
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <wincrypt.h>
#include <winternl.h>
#include <io.h>
#include <fcntl.h>
#include <uniwidth.h>
#include <wchar.h>

int
snag_isatty(int fd)
{
    intptr_t handle = _get_osfhandle(fd);
    DWORD mode;

    if (handle == -1) {
        errno = EBADF;
        return 0;
    }
    if (GetConsoleMode((HANDLE)handle, &mode)) return 1;
    errno = ENOTTY;
    return 0;
}

int
snag_sleep_ms(unsigned int milliseconds)
{
    if (milliseconds > INT_MAX) return snag_errno(EINVAL);
    Sleep(milliseconds);
    return 0;
}

void
snag_ignore_sigpipe(void)
{
    /* Windows reports broken-pipe I/O errors without a SIGPIPE signal. */
}

bool
snag_text_locale_init(void)
{
    /* Paths, scalar widths and regex use explicit UTF-8, not msvcrt multibyte I/O. */
    return setlocale(LC_CTYPE, "C") != NULL;
}

static int
path_error(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        errno = ENOENT;
        break;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        errno = EEXIST;
        break;
    case ERROR_DIR_NOT_EMPTY:
        errno = ENOTEMPTY;
        break;
    case ERROR_NOT_SAME_DEVICE:
        errno = EXDEV;
        break;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        errno = EBUSY;
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
        errno = EACCES;
        break;
    case ERROR_INVALID_HANDLE:
        errno = EBADF;
        break;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        errno = ENOMEM;
        break;
    case ERROR_FILENAME_EXCED_RANGE:
        errno = ENAMETOOLONG;
        break;
    case ERROR_NO_UNICODE_TRANSLATION:
        errno = EILSEQ;
        break;
    case ERROR_DIRECTORY:
        errno = ENOTDIR;
        break;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
        errno = ENOTSUP;
        break;
    case ERROR_CANT_RESOLVE_FILENAME:
        errno = ELOOP;
        break;
    case ERROR_INVALID_NAME:
    case ERROR_INVALID_PARAMETER:
        errno = EINVAL;
        break;
    default:
        errno = EIO;
        break;
    }
    return -1;
}

static TOKEN_USER *
token_user(HANDLE token)
{
    DWORD size = 0;
    TOKEN_USER *user;

    (void)GetTokenInformation(token, TokenUser, NULL, 0, &size);
    if (!size) {
        path_error(GetLastError());
        return NULL;
    }
    user = malloc(size);
    if (user && !GetTokenInformation(token, TokenUser, user, size, &size)) {
        DWORD error = GetLastError();
        free(user);
        path_error(error);
        return NULL;
    }
    return user;
}

wchar_t *
snag_utf8_to_wide(const char *path)
{
    wchar_t *wide;
    size_t len;

    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    len = strlen(path);
    if (len > INT_MAX || len > SIZE_MAX / sizeof(*wide) - 1u) {
        errno = E2BIG;
        return NULL;
    }
    wide = malloc((len + 1u) * sizeof(*wide));
    if (!wide) return NULL;
    size_t units = 0;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = snag_utf8_decode((const unsigned char *)path + i, len - i, &cp);
        if (!n) {
            free(wide);
            errno = EILSEQ;
            return NULL;
        }
        if (cp <= 0xffffu)
            wide[units++] = (wchar_t)cp;
        else {
            cp -= 0x10000u;
            wide[units++] = (wchar_t)(0xd800u + (cp >> 10));
            wide[units++] = (wchar_t)(0xdc00u + (cp & 0x3ffu));
        }
        i += n;
    }
    wide[units] = 0;
    return wide;
}

static wchar_t *
wide_path(const char *path)
{
    if (path && strlen(path) > SNAG_PATH_MAX_BYTES) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return snag_utf8_to_wide(path);
}

static bool private_dacl(PACL dacl, PSID owner);

ssize_t
snag_utf16_to_utf8(const wchar_t *text, size_t count, char *out, size_t capacity)
{
    size_t used = 0;
    if (!text && count) return snag_errno(EINVAL);
    for (size_t i = 0; i < count; ++i) {
        uint32_t cp = (uint16_t)text[i];
        if (cp >= 0xd800u && cp <= 0xdbffu) {
            if (++i == count || text[i] < 0xdc00u || text[i] > 0xdfffu) return snag_errno(EILSEQ);
            cp = 0x10000u + ((cp - 0xd800u) << 10) + ((uint16_t)text[i] - 0xdc00u);
        } else if (cp >= 0xdc00u && cp <= 0xdfffu)
            return snag_errno(EILSEQ);
        size_t width = cp < 0x80u ? 1u : cp < 0x800u ? 2u : cp < 0x10000u ? 3u : 4u;
        if (used > (size_t)SSIZE_MAX - width) return snag_errno(EOVERFLOW);
        if (out) {
            if (used > capacity || width > capacity - used) return snag_errno(E2BIG);
            if (width == 1u)
                out[used] = (char)cp;
            else {
                unsigned int prefix = width == 2u ? 0xc0u : width == 3u ? 0xe0u : 0xf0u;
                out[used] = (char)(prefix | (cp >> (6u * (width - 1u))));
                for (size_t j = 1u; j < width; ++j)
                    out[used + j] = (char)(0x80u | ((cp >> (6u * (width - 1u - j))) & 0x3fu));
            }
        }
        used += width;
    }
    return (ssize_t)used;
}

char *
snag_wide_to_utf8(const wchar_t *wide)
{
    if (!wide) {
        errno = EINVAL;
        return NULL;
    }
    size_t units = wcslen(wide) + 1u;
    ssize_t size = snag_utf16_to_utf8(wide, units, NULL, 0);
    if (size < 0) return NULL;
    char *out = malloc((size_t)size);
    if (out && snag_utf16_to_utf8(wide, units, out, (size_t)size) < 0) {
        free(out);
        return NULL;
    }
    return out;
}

void
snag_arguments_free(char **argv)
{
    if (!argv) return;
    for (size_t i = 0; argv[i]; ++i) free(argv[i]);
    free(argv);
}

char **
snag_wide_arguments(int argc, wchar_t **wide)
{
    if (argc < 1 || !wide || (size_t)argc >= SIZE_MAX / sizeof(char *)) {
        errno = EINVAL;
        return NULL;
    }
    char **out = calloc((size_t)argc + 1u, sizeof(*out));
    if (!out) return NULL;
    for (int i = 0; i < argc; ++i) {
        if (!wide[i] || !(out[i] = snag_wide_to_utf8(wide[i]))) {
            snag_arguments_free(out);
            return NULL;
        }
    }
    return out;
}

char *
snag_environment(const char *name)
{
    wchar_t *key = wide_path(name);
    if (!key) return NULL;
    SetLastError(ERROR_SUCCESS);
    DWORD size = GetEnvironmentVariableW(key, NULL, 0);
    if (!size) {
        DWORD error = GetLastError();
        free(key);
        if (error == ERROR_SUCCESS) return strdup("");
        if (error == ERROR_ENVVAR_NOT_FOUND)
            errno = ENOENT;
        else
            path_error(error);
        return NULL;
    }
    if (size > 32768u) {
        free(key);
        errno = E2BIG;
        return NULL;
    }
    wchar_t *value = calloc(size, sizeof(*value));
    if (!value) {
        free(key);
        return NULL;
    }
    DWORD got = GetEnvironmentVariableW(key, value, size);
    free(key);
    char *out = NULL;
    if (got < size && got)
        out = snag_wide_to_utf8(value);
    else
        errno = EAGAIN; /* The environment changed between the size and read. */
    volatile wchar_t *wipe = value;
    for (DWORD i = 0; i < size; ++i) wipe[i] = 0;
    free(value);
    return out;
}

char *
snag_home_directory(void)
{
    char *path = snag_environment("HOME");
    if (!path && errno != ENOENT) return NULL;
    if (!path || !*path) {
        free(path);
        path = snag_environment("USERPROFILE");
    }
    if (path) snag_path_slashes(path);
    return path;
}

bool
snag_environment_prefix(const char *entry, const char *prefix)
{
    return _strnicmp(entry, prefix, strlen(prefix)) == 0;
}

char **
snag_environment_entries(void)
{
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) {
        path_error(GetLastError());
        return NULL;
    }
    size_t count = 0, at = 0;
    for (const wchar_t *p = block; *p; p += wcslen(p) + 1u) ++count;
    char **entries = calloc(count + 1u, sizeof(*entries));
    if (entries)
        for (const wchar_t *p = block; *p; p += wcslen(p) + 1u)
            if (!(entries[at++] = snag_wide_to_utf8(p))) {
                snag_environment_entries_free(entries);
                entries = NULL;
                break;
            }
    (void)FreeEnvironmentStringsW(block);
    return entries;
}

char *
snag_default_shell(void)
{
    wchar_t directory[32768];
    DWORD len = GetSystemDirectoryW(directory, 32768u - 9u);
    if (!len || len >= 32768u - 9u) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    memcpy(directory + len, L"\\cmd.exe", 9u * sizeof(*directory));
    return snag_wide_to_utf8(directory);
}

char *
snag_program_path(const char *program)
{
    wchar_t path[32768];
    (void)program;
    DWORD size = GetModuleFileNameW(NULL, path, 32768u);
    if (!size || size >= 32768u) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    char *out = snag_wide_to_utf8(path);
    if (out) snag_path_slashes(out);
    return out;
}

static int
cmd_byte(struct snag_buf *out, unsigned char c)
{
    if (c == '%') return snag_buf_append(out, "!snpct!", 7u);
    if (c == '!') return snag_buf_append(out, "!snbang!", 8u);
    if (c == '^') return snag_buf_append(out, "!sncaret!", 9u);
    if (strchr("()%!^\"<>&|", c) && snag_buf_putc(out, '^') < 0) return -1;
    return snag_buf_putc(out, c);
}

const char *
snag_command_shell_note(void)
{
    return " (cmd.exe, delayed expansion off)";
}

int
snag_command_argument(struct snag_buf *command, const char *argument)
{
    const unsigned char *p = (const unsigned char *)argument;
    bool executable = command->len == 0;
    if (strchr(argument, '\r') || strchr(argument, '\n')) return snag_errno(EINVAL);
    if (executable) {
        if (strchr(argument, '"')) return snag_errno(EINVAL);
        if (snag_buf_putc(command, '"') < 0) return -1;
        for (; *p; ++p) {
            int rc = *p == '%' || *p == '!' || *p == '^' ? cmd_byte(command, *p)
                                                         : snag_buf_putc(command, *p);
            if (rc < 0) return -1;
        }
        return snag_buf_putc(command, '"');
    }
    if (snag_buf_putc(command, ' ') < 0 || cmd_byte(command, '"') < 0) return -1;
    while (*p) {
        size_t slashes = 0;
        while (*p == '\\') {
            ++slashes;
            ++p;
        }
        size_t count = !*p || *p == '"' ? 2u * slashes : slashes;
        while (count--)
            if (snag_buf_putc(command, '\\') < 0) return -1;
        if (*p == '"' && snag_buf_putc(command, '\\') < 0) return -1;
        if (*p && cmd_byte(command, *p++) < 0) return -1;
    }
    return cmd_byte(command, '"');
}

int
snag_command_finish(struct snag_buf *command)
{
    struct snag_buf script, result;
    snag_buf_init(&script, command->max);
    snag_buf_init(&result, command->max);
    char *shell = snag_default_shell();
    int rc = -1;
    if (!shell) goto out;
    if (strpbrk(shell, "%!\r\n\"")) {
        errno = EINVAL;
        goto out;
    }
    if (snag_buf_printf(&script, "set \"snpct=%%\"&set \"snbang=^!\"&set sncaret=^^&") < 0 ||
        snag_buf_append(&script, command->data, command->len) < 0 ||
        snag_buf_printf(&result, "\"%s\" /d /v:on /s /c ^\"", shell) < 0)
        goto out;
    for (size_t i = 0; i < script.len; ++i) {
        unsigned char c = script.data[i];
        if (c == '!') {
            if (snag_buf_append(&result, "^!", 2u) < 0) goto out;
        } else {
            if (strchr("()% ^\"<>&|", c) && snag_buf_putc(&result, '^') < 0) goto out;
            if (snag_buf_putc(&result, c) < 0) goto out;
        }
    }
    if (snag_buf_append(&result, "^\"", 2u) < 0) goto out;
    snag_buf_free(command);
    *command = result;
    memset(&result, 0, sizeof(result));
    rc = 0;
out:
    free(shell);
    snag_buf_free(&script);
    snag_buf_free(&result);
    return rc;
}

int
snag_hostname(char *out, size_t size)
{
    wchar_t name[256];
    DWORD count = 256;
    if (!out || !size || size > INT_MAX) return snag_errno(EINVAL);
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &count) || !count || !name[0]) {
        count = 256;
        if (!GetComputerNameW(name, &count)) return path_error(GetLastError());
    }
    return snag_utf16_to_utf8(name, wcslen(name) + 1u, out, size) < 0 ? -1 : 0;
}

int
snag_file_executable(const char *path)
{
    wchar_t *wide = wide_path(path);
    if (!wide) return -1;
    HANDLE file = CreateFileW(wide, FILE_EXECUTE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD error = GetLastError();
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return path_error(error);
    (void)CloseHandle(file);
    return 0;
}

int
snag_editor_run(const char *path, bool *success, void (*service)(void *), int (*suspend)(void *),
    void *opaque, const struct snag_terminal_profile *profile)
{
    (void)profile;
    (void)suspend;
    wchar_t *file = wide_path(path);
    DWORD editor_len = GetEnvironmentVariableW(L"EDITOR", NULL, 0);
    int rc = -1;
    *success = false;
    if (!file) return -1;
    if (!editor_len) {
        free(file);
        return snag_errno(ENOENT);
    }
    size_t capacity = (size_t)editor_len + 2u * wcslen(file) + 5u;
    if (capacity > 32768u) {
        free(file);
        return snag_errno(E2BIG);
    }
    wchar_t *command = calloc(capacity, sizeof(*command));
    if (!command) {
        free(file);
        return -1;
    }
    DWORD got = GetEnvironmentVariableW(L"EDITOR", command, editor_len);
    if (!got || got >= editor_len) {
        errno = EINVAL;
        goto out;
    }
    size_t at = got;
    command[at++] = L' ';
    command[at++] = L'"';
    for (size_t i = 0; file[i];) {
        size_t slashes = 0;
        while (file[i] == L'\\') {
            ++slashes;
            ++i;
        }
        size_t copies = !file[i] || file[i] == L'"' ? 2u * slashes : slashes;
        while (copies--) command[at++] = L'\\';
        if (file[i] == L'"') command[at++] = L'\\';
        if (file[i]) command[at++] = file[i++];
    }
    command[at++] = L'"';
    command[at] = 0;
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &child)) {
        path_error(GetLastError());
        goto out;
    }
    (void)CloseHandle(child.hThread);
    DWORD status;
    DWORD waited;
    do {
        waited = WaitForSingleObject(child.hProcess, service ? 25u : INFINITE);
        if (waited == WAIT_TIMEOUT && service) service(opaque);
    } while (waited == WAIT_TIMEOUT);
    if (waited != WAIT_OBJECT_0 || !GetExitCodeProcess(child.hProcess, &status))
        path_error(GetLastError());
    else {
        *success = status == 0;
        rc = 0;
    }
    (void)CloseHandle(child.hProcess);
out:
    free(command);
    free(file);
    return rc;
}

const char *
snag_default_pager(void)
{
    wchar_t path[32768];
    DWORD size = SearchPathW(NULL, L"less", L".exe", 32768u, path, NULL);
    if (!size || size >= 32768u) return NULL;
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)
               ? "less -FX"
               : NULL;
}

/* The same command template serves generated text and local files. */
struct snag_pager {
    HANDLE process;
    wchar_t *path;
    bool done;
};

static struct snag_pager *
pager_start_file(const char *command, const wchar_t *file)
{
    wchar_t *template = NULL, *quoted = NULL, *line = NULL;
    PROCESS_INFORMATION child;
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    size_t at, occurrences = 0u, quoted_size, line_size;
    struct snag_pager *job = calloc(1u, sizeof(*job));
    if (!job) return NULL;
    if (!(template = snag_utf8_to_wide(command))) goto out;
    for (const wchar_t *p = template; (p = wcsstr(p, L"%s")) != NULL; p += 2) ++occurrences;
    quoted_size = wcslen(file) * 2u + 3u;
    if (!(quoted = calloc(quoted_size, sizeof(*quoted)))) goto out;
    at = 0u;
    quoted[at++] = L'"';
    for (size_t i = 0u; file[i];) {
        size_t slashes = 0u;
        while (file[i] == L'\\') {
            ++slashes;
            ++i;
        }
        size_t copies = !file[i] || file[i] == L'"' ? 2u * slashes : slashes;
        while (copies--) quoted[at++] = L'\\';
        if (file[i] == L'"') quoted[at++] = L'\\';
        if (file[i]) quoted[at++] = file[i++];
    }
    quoted[at++] = L'"';
    quoted[at] = 0;
    line_size = wcslen(template) + (occurrences + 2u) * (at + 1u) + 4u;
    if (!(line = calloc(line_size, sizeof(*line)))) goto out;
    if (occurrences) {
        size_t out = 0u, quoted_length = wcslen(quoted);
        for (const wchar_t *p = template; *p;) {
            if (p[0] == L'%' && p[1] == L's') {
                memcpy(line + out, quoted, quoted_length * sizeof(*line));
                out += quoted_length;
                p += 2;
            } else {
                line[out++] = *p++;
            }
        }
        line[out] = 0;
    } else {
        size_t template_length = wcslen(template), quoted_length = wcslen(quoted);
        memcpy(line, template, template_length * sizeof(*line));
        line[template_length] = L' ';
        memcpy(line + template_length + 1u, quoted, (quoted_length + 1u) * sizeof(*line));
    }
    if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &child)) {
        path_error(GetLastError());
        goto out;
    }
    (void)CloseHandle(child.hThread);
    job->process = child.hProcess;
    free(template);
    free(quoted);
    free(line);
    return job;
out:
    free(template);
    free(quoted);
    free(line);
    free(job);
    return NULL;
}

int
snag_pager_poll(struct snag_pager *job, bool *shown, int (*suspend)(void *), void *opaque)
{
    (void)suspend;
    (void)opaque;
    *shown = false;
    DWORD waited = WaitForSingleObject(job->process, 0);
    if (waited == WAIT_TIMEOUT) return 0;
    if (waited != WAIT_OBJECT_0) return path_error(GetLastError());
    job->done = true;
    *shown = true;
    return 1;
}

void
snag_pager_close(struct snag_pager *job)
{
    if (!job) return;
    if (!job->done) {
        (void)TerminateProcess(job->process, 1u);
        (void)WaitForSingleObject(job->process, INFINITE);
    }
    (void)CloseHandle(job->process);
    if (job->path) (void)DeleteFileW(job->path);
    free(job->path);
    free(job);
}

struct snag_pager *
snag_pager_start(const char *command, const char *path, const char *text, size_t length,
    const struct snag_terminal_profile *profile)
{
    (void)profile;
    if (path) {
        wchar_t *wide = snag_utf8_to_wide(path);
        if (!wide) return NULL;
        struct snag_pager *job = pager_start_file(command, wide);
        free(wide);
        return job;
    }
    wchar_t directory[32768], file[32768];
    DWORD written;
    HANDLE handle = INVALID_HANDLE_VALUE;
    struct snag_pager *job = NULL;
    if (!GetTempPathW(32768u, directory) || !GetTempFileNameW(directory, L"snp", 0, file)) {
        path_error(GetLastError());
        return NULL;
    }
    wchar_t *owned = _wcsdup(file);
    if (!owned) goto out;
    handle = CreateFileW(
        file, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        path_error(GetLastError());
        goto out;
    }
    for (size_t at = 0u; at < length;) {
        size_t chunk = length - at > 0x40000000u ? 0x40000000u : length - at;
        if (!WriteFile(handle, text + at, (DWORD)chunk, &written, NULL) || !written) {
            path_error(GetLastError());
            goto out;
        }
        at += (size_t)written;
    }
    if (!CloseHandle(handle)) {
        handle = INVALID_HANDLE_VALUE;
        path_error(GetLastError());
        goto out;
    }
    handle = INVALID_HANDLE_VALUE;
    job = pager_start_file(command, file);
    if (job) {
        job->path = owned;
        owned = NULL;
    }
out:
    if (handle != INVALID_HANDLE_VALUE) (void)CloseHandle(handle);
    if (!job) (void)DeleteFileW(file);
    free(owned);
    return job;
}

static int
pager_wait(struct snag_pager *job, bool *shown, void (*service)(void *), int (*suspend)(void *),
    void *opaque)
{
    *shown = false;
    if (!job) return -1;
    int rc;
    while ((rc = snag_pager_poll(job, shown, suspend, opaque)) == 0) {
        if (service) service(opaque);
        (void)snag_sleep_ms(25u);
    }
    int failure = errno;
    snag_pager_close(job);
    errno = failure;
    return rc < 0 ? -1 : 0;
}

int
snag_pager_file(const char *command, const char *path, bool *shown, void (*service)(void *),
    int (*suspend)(void *), void *opaque, const struct snag_terminal_profile *profile)
{
    return pager_wait(
        snag_pager_start(command, path, NULL, 0u, profile), shown, service, suspend, opaque);
}

int
snag_pager_show(const char *command, const char *text, size_t length, bool *shown,
    void (*service)(void *), int (*suspend)(void *), void *opaque,
    const struct snag_terminal_profile *profile)
{
    return pager_wait(
        snag_pager_start(command, NULL, text, length, profile), shown, service, suspend, opaque);
}

struct nt_path {
    wchar_t *wide;
    UNICODE_STRING name;
    HANDLE parent;
    bool allocated_name;
};

static void
nt_path_free(struct nt_path *path)
{
    if (path->allocated_name) RtlFreeUnicodeString(&path->name);
    free(path->wide);
}

static int
nt_path_init(struct nt_path *out, int dirfd, const char *path, bool relative)
{
    memset(out, 0, sizeof(*out));
    out->wide = wide_path(path);
    if (!out->wide) return -1;
    if (!*out->wide) return snag_errno(ENOENT);
    if (relative && !snag_path_root_len(path)) {
        BY_HANDLE_FILE_INFORMATION info;
        intptr_t parent = _get_osfhandle(dirfd);
        if (parent == -1) return snag_errno(EBADF);
        if (!GetFileInformationByHandle((HANDLE)parent, &info)) return path_error(GetLastError());
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return snag_errno(ENOTDIR);
        if (*out->wide == L'/' || *out->wide == L'\\') return snag_errno(EINVAL);
        for (wchar_t *p = out->wide; *p; ++p)
            if (*p == L'/') *p = L'\\';
        out->name.Buffer = out->wide;
        out->name.Length = (USHORT)(wcslen(out->wide) * sizeof(*out->wide));
        out->name.MaximumLength = out->name.Length + sizeof(*out->wide);
        out->parent = (HANDLE)parent;
    } else {
        if (!(BOOLEAN)RtlDosPathNameToNtPathName_U(out->wide, &out->name, NULL, NULL))
            return snag_errno(EINVAL);
        out->allocated_name = true;
    }
    return 0;
}

static HANDLE
nt_open(const struct nt_path *path, DWORD access, DWORD options)
{
    HANDLE handle = NULL;
    OBJECT_ATTRIBUTES attributes = {0};
    IO_STATUS_BLOCK io;

    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = path->parent;
    attributes.ObjectName = (UNICODE_STRING *)&path->name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    NTSTATUS status = NtCreateFile(&handle, access | SYNCHRONIZE, &attributes, &io, NULL, 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | options, NULL, 0);
    if (status < 0) {
        path_error(RtlNtStatusToDosError(status));
        return NULL;
    }
    return handle;
}

static int
file_info(HANDLE handle, snag_file_info *out)
{
    BY_HANDLE_FILE_INFORMATION info;
    snag_file_info st = {0};
    DWORD type;

    if (!out) return snag_errno(EINVAL);
    SetLastError(ERROR_SUCCESS);
    type = GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN) {
        DWORD code = GetLastError();
        return path_error(code ? code : ERROR_NOT_SUPPORTED);
    }
    if (type == FILE_TYPE_DISK) {
        if (!GetFileInformationByHandle(handle, &info)) return path_error(GetLastError());
        st.st_dev = info.dwVolumeSerialNumber;
        st.st_ino = ((uint64_t)info.nFileIndexHigh << 32u) | info.nFileIndexLow;
        st.st_nlink = info.nNumberOfLinks;
        st.st_size = (int64_t)(((uint64_t)info.nFileSizeHigh << 32u) | info.nFileSizeLow);
        uint64_t ticks = ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32u) |
                         info.ftLastWriteTime.dwLowDateTime;
        st.st_mtime = (int64_t)(ticks / 10000000u) - INT64_C(11644473600);
        st.mtime_nsec = (unsigned int)((ticks % 10000000u) * 100u);
        if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            st.st_mode = S_IFLNK;
        else if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            st.st_mode = S_IFDIR;
        else
            st.st_mode = S_IFREG;
        /* Attribute bits are not a Unix permission or Windows ACL snapshot. */
        st.st_mode |= 0400u;
        if (S_ISDIR(st.st_mode)) st.st_mode |= 0100u;
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) st.st_mode |= 0200u;
    } else if (type == FILE_TYPE_CHAR) {
        st.st_mode = S_IFCHR;
        st.st_rdev = (uint64_t)(uintptr_t)handle;
    } else if (type == FILE_TYPE_PIPE) {
        st.st_mode = S_IFIFO;
    } else {
        return path_error(ERROR_NOT_SUPPORTED);
    }
    *out = st;
    return 0;
}

int
snag_fstat(int fd, snag_file_info *out)
{
    intptr_t handle = _get_osfhandle(fd);

    if (handle == -1) return snag_errno(EBADF);
    return file_info((HANDLE)handle, out);
}

static int
path_stat(int dirfd, const char *path, bool relative, bool nofollow, snag_file_info *out)
{
    HANDLE handle = NULL;
    struct nt_path name;
    int rc = -1, error;

    if (nt_path_init(&name, dirfd, path, relative) < 0) goto out;
    handle = nt_open(&name, FILE_READ_ATTRIBUTES, nofollow ? FILE_OPEN_REPARSE_POINT : 0);
    if (!handle) goto out;
    rc = file_info(handle, out);
out:
    error = errno;
    if (handle && !CloseHandle(handle) && rc == 0) {
        path_error(GetLastError());
        error = errno;
        rc = -1;
    }
    nt_path_free(&name);
    errno = error;
    return rc;
}

int
snag_stat(const char *path, snag_file_info *out)
{
    return path_stat(-1, path, false, false, out);
}

int
snag_cwd_probe(const char *path)
{
    snag_file_info info;
    if (snag_stat(path, &info) < 0) return errno;
    return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
}

int
snag_lstat(const char *path, snag_file_info *out)
{
    return path_stat(-1, path, false, true, out);
}

int
snag_lstat_at(int dirfd, const char *path, snag_file_info *out)
{
    return path_stat(dirfd, path, true, true, out);
}

int
snag_unlink_at(int dirfd, const char *path, bool directory)
{
    struct nt_path name;
    HANDLE handle = NULL;
    snag_file_info info;
    FILE_DISPOSITION_INFORMATION dispose = {TRUE};
    IO_STATUS_BLOCK io;
    NTSTATUS status;
    int rc = -1, error;

    if (nt_path_init(&name, dirfd, path, true) < 0) goto out;
    handle = nt_open(&name, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN_REPARSE_POINT);
    if (!handle || file_info(handle, &info) < 0) goto out;
    if (directory != (S_ISDIR(info.st_mode) != 0)) {
        errno = directory ? ENOTDIR : EISDIR;
        goto out;
    }
    status =
        NtSetInformationFile(handle, &io, &dispose, sizeof(dispose), FileDispositionInformation);
    rc = status < 0 ? path_error(RtlNtStatusToDosError(status)) : 0;
out:
    error = errno;
    if (handle && !CloseHandle(handle) && rc == 0) {
        path_error(GetLastError());
        error = errno;
        rc = -1;
    }
    nt_path_free(&name);
    errno = error;
    return rc;
}

static int
set_file_name(int from_dir, const char *from, int to_dir, const char *to, bool link)
{
    struct nt_path source, target = {0};
    HANDLE handle = NULL;
    FILE_RENAME_INFORMATION *rename = NULL;
    IO_STATUS_BLOCK io;
    NTSTATUS status;
    size_t bytes;
    int rc = -1, error;

    if (nt_path_init(&source, from_dir, from, true) < 0 ||
        nt_path_init(&target, to_dir, to, true) < 0)
        goto out;
    handle = nt_open(&source, DELETE, FILE_OPEN_REPARSE_POINT);
    if (!handle) goto out;
    bytes = offsetof(FILE_RENAME_INFORMATION, FileName) + target.name.Length;
    rename = calloc(1u, bytes);
    if (!rename) goto out;
    /* FileLinkInformation has the same native name-record layout. */
    rename->ReplaceIfExists = !link;
    rename->RootDirectory = target.parent;
    rename->FileNameLength = target.name.Length;
    memcpy(rename->FileName, target.name.Buffer, target.name.Length);
    status = NtSetInformationFile(
        handle, &io, rename, (ULONG)bytes, link ? FileLinkInformation : FileRenameInformation);
    rc = status < 0 ? path_error(RtlNtStatusToDosError(status)) : 0;
out:
    error = errno;
    if (handle && !CloseHandle(handle) && rc == 0) {
        path_error(GetLastError());
        error = errno;
        rc = -1;
    }
    free(rename);
    nt_path_free(&source);
    nt_path_free(&target);
    errno = error;
    return rc;
}

int
snag_rename_at(int from_dir, const char *from, int to_dir, const char *to)
{
    return set_file_name(from_dir, from, to_dir, to, false);
}

int
snag_link_at(int from_dir, const char *from, int to_dir, const char *to)
{
    return set_file_name(from_dir, from, to_dir, to, true);
}

static bool
filesystem_path(const struct nt_path *name)
{
    return name->parent ||
           (name->name.Length >= 7u * sizeof(WCHAR) && !wcsncmp(name->name.Buffer, L"\\??\\", 4u) &&
               ((name->name.Buffer[5] == L':' && name->name.Buffer[6] == L'\\') ||
                   (name->name.Length >= 8u * sizeof(WCHAR) &&
                       !wcsncmp(name->name.Buffer + 4u, L"UNC\\", 4u))));
}

static int
open_read(int dirfd, const char *path, bool relative, bool directory, bool security)
{
    struct nt_path name;
    HANDLE handle = NULL;
    snag_file_info info;
    int fd = -1, error;
    size_t root = snag_path_root_len(path);

    if (!path || ((!root && (path[0] == '/' || path[0] == '\\')) || strchr(path + root, ':')))
        return snag_errno(EINVAL);
    if (nt_path_init(&name, dirfd, path, relative) < 0) goto out;
    /* NT reopens the held directory with an empty name; a literal dot is invalid. */
    if (name.parent && !strcmp(path, ".")) name.name.Length = 0;
    /* DOS aliases such as C:\\NUL can translate outside a filesystem root. */
    if (!filesystem_path(&name)) {
        errno = EACCES;
        goto out;
    }
    handle = nt_open(&name, FILE_READ_DATA | FILE_READ_ATTRIBUTES | (security ? READ_CONTROL : 0),
        FILE_OPEN_REPARSE_POINT | (directory ? FILE_DIRECTORY_FILE : 0));
    if (!handle || file_info(handle, &info) < 0) goto out;
    if (S_ISLNK(info.st_mode)) {
        errno = ELOOP;
        goto out;
    }
    if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
        errno = EACCES;
        goto out;
    }
    fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd >= 0) handle = NULL;
out:
    error = errno;
    if (handle) (void)CloseHandle(handle);
    nt_path_free(&name);
    errno = error;
    return fd;
}

int
snag_create_output_at(int dirfd, const char *path)
{
    struct nt_path name;
    OBJECT_ATTRIBUTES attributes = {0};
    IO_STATUS_BLOCK io;
    HANDLE handle = NULL;
    NTSTATUS status;
    int fd = -1, error;

    if (nt_path_init(&name, dirfd, path, true) < 0) goto out;
    if (!filesystem_path(&name)) {
        errno = EACCES;
        goto out;
    }
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = name.parent;
    attributes.ObjectName = &name.name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    status = NtCreateFile(&handle, FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE, &attributes,
        &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_CREATE,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, NULL, 0);
    if (status < 0) {
        handle = NULL;
        path_error(RtlNtStatusToDosError(status));
        goto out;
    }
    fd = _open_osfhandle((intptr_t)handle, _O_BINARY | _O_RDWR | _O_NOINHERIT);
    if (fd >= 0) handle = NULL;
out:
    error = errno;
    if (handle) {
        FILE_DISPOSITION_INFORMATION dispose = {TRUE};
        (void)NtSetInformationFile(
            handle, &io, &dispose, sizeof(dispose), FileDispositionInformation);
        (void)CloseHandle(handle);
    }
    nt_path_free(&name);
    errno = error;
    return fd;
}

int
snag_open_read(const char *path, bool directory)
{
    return open_read(-1, path, false, directory, false);
}

int
snag_open_secret_file(const char *path)
{
    char *resolved = snag_realpath(path);
    int fd, saved;

    if (!resolved) return -1;
    fd = snag_open_read(resolved, false);
    saved = errno;
    free(resolved);
    errno = saved;
    return fd;
}

int
snag_dup_read(int fd)
{
    intptr_t original = _get_osfhandle(fd);
    HANDLE copy;

    if (original == -1) return snag_errno(EBADF);
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)original, GetCurrentProcess(), &copy, 0,
            FALSE, DUPLICATE_SAME_ACCESS))
        return path_error(GetLastError());
    int result = _open_osfhandle((intptr_t)copy, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (result < 0) {
        int saved = errno;
        (void)CloseHandle(copy);
        errno = saved;
    }
    return result;
}

struct tm *
snag_localtime(const time_t *seconds, struct tm *out)
{
    return localtime_s(out, seconds) == 0 ? out : NULL;
}

struct tm *
snag_gmtime(const time_t *seconds, struct tm *out)
{
    return gmtime_s(out, seconds) == 0 ? out : NULL;
}

int
snag_open_read_at(int dirfd, const char *path, bool directory)
{
    return open_read(dirfd, path, true, directory, false);
}

int
snag_open_read_security_at(int dirfd, const char *path, bool directory)
{
    return open_read(dirfd, path, true, directory, true);
}

int
snag_lock_file(int fd, bool wait)
{
    intptr_t handle = _get_osfhandle(fd);
    OVERLAPPED offset = {0};

    if (handle == -1) return snag_errno(EBADF);
    if (LockFileEx((HANDLE)handle, LOCKFILE_EXCLUSIVE_LOCK | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY),
            0, MAXDWORD, MAXDWORD, &offset))
        return 0;
    DWORD error = GetLastError();
    if (error == ERROR_LOCK_VIOLATION) return snag_errno(EAGAIN);
    return path_error(error);
}

void
snag_path_slashes(char *path)
{
    for (; *path; ++path)
        if (*path == '\\') *path = '/';
}

int64_t
snag_seek(int fd, int64_t offset, int whence)
{
    return _lseeki64(fd, offset, whence);
}

int
snag_truncate(int fd, int64_t size)
{
    intptr_t handle = _get_osfhandle(fd);
    FILE_END_OF_FILE_INFORMATION end;
    IO_STATUS_BLOCK io;
    NTSTATUS status;

    if (handle == -1 || size < 0) {
        errno = handle == -1 ? EBADF : EINVAL;
        return -1;
    }
    end.EndOfFile.QuadPart = size;
    status = NtSetInformationFile((HANDLE)handle, &io, &end, sizeof(end), FileEndOfFileInformation);
    return status < 0 ? path_error(RtlNtStatusToDosError(status)) : 0;
}

ssize_t
snag_pread(int fd, void *buffer, size_t size, int64_t offset)
{
    intptr_t original = _get_osfhandle(fd);
    FILE_ACCESS_INFORMATION access;
    UNICODE_STRING empty = {0};
    OBJECT_ATTRIBUTES attributes = {0};
    IO_STATUS_BLOCK io;
    LARGE_INTEGER position;
    HANDLE handle = NULL;
    NTSTATUS status;
    DWORD got = 0, error = ERROR_SUCCESS;

    if (original == -1 || offset < 0 || size > INT_MAX || (!buffer && size)) {
        errno = original == -1 ? EBADF : EINVAL;
        return -1;
    }
    status = NtQueryInformationFile(
        (HANDLE)original, &io, &access, sizeof(access), FileAccessInformation);
    if (status < 0) return path_error(RtlNtStatusToDosError(status));
    if (!(access.AccessFlags & FILE_READ_DATA)) return snag_errno(EBADF);
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = (HANDLE)original;
    attributes.ObjectName = &empty;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    status = NtCreateFile(&handle, FILE_READ_DATA | SYNCHRONIZE, &attributes, &io, NULL, 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (status < 0) return path_error(RtlNtStatusToDosError(status));
    position.QuadPart = offset;
    if (!SetFilePointerEx(handle, position, NULL, FILE_BEGIN) ||
        !ReadFile(handle, buffer, (DWORD)size, &got, NULL))
        error = GetLastError();
    if (!CloseHandle(handle) && !error) error = GetLastError();
    return error ? path_error(error) : (ssize_t)got;
}

int
snag_directory_lock_acquire(int fd, struct snag_directory_lock *lock)
{
    snag_file_info info;
    char name[96];
    HANDLE mutex;
    DWORD result, error;

    if (!lock || lock->fd >= 0) return snag_errno(EINVAL);
    if (snag_fstat(fd, &info) < 0) return -1;
    if (!S_ISDIR(info.st_mode)) return snag_errno(ENOTDIR);
    (void)snprintf(name, sizeof(name), "Global\\snajpagent-config-%016llx-%016llx",
        (unsigned long long)info.st_dev, (unsigned long long)info.st_ino);
    mutex = CreateMutexA(NULL, FALSE, name);
    if (!mutex) return path_error(GetLastError());
    result = WaitForSingleObject(mutex, 0);
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) {
        lock->fd = fd;
        lock->mutex = mutex;
        return 0;
    }
    error = GetLastError();
    (void)CloseHandle(mutex);
    if (result == WAIT_TIMEOUT) return snag_errno(EAGAIN);
    return path_error(error);
}

int
snag_directory_lock_release(struct snag_directory_lock *lock)
{
    DWORD error = ERROR_SUCCESS;

    if (lock->fd < 0) return 0;
    if (!ReleaseMutex(lock->mutex)) error = GetLastError();
    if (!CloseHandle(lock->mutex) && error == ERROR_SUCCESS) error = GetLastError();
    lock->fd = -1;
    lock->mutex = NULL;
    return error == ERROR_SUCCESS ? 0 : path_error(error);
}

/* This native ABI predates the convenience Win32 directory-handle API. */
NTSYSAPI NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
    PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);

struct snag_directory {
    int fd;
    bool started, finished;
    char name[1024];
};

struct snag_directory *
snag_directory_open(int fd)
{
    snag_file_info info;
    struct snag_directory *dir;

    if (snag_fstat(fd, &info) < 0) return NULL;
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return NULL;
    }
    dir = calloc(1u, sizeof(*dir));
    if (dir) dir->fd = fd;
    return dir;
}

const char *
snag_directory_next(struct snag_directory *dir)
{
    union {
        FILE_NAMES_INFORMATION align;
        unsigned char bytes[2048];
    } record;
    FILE_NAMES_INFORMATION *info = &record.align;
    IO_STATUS_BLOCK io = {0};
    NTSTATUS status;
    ssize_t bytes;
    size_t header = offsetof(FILE_NAMES_INFORMATION, FileName);

    if (!dir) {
        errno = EINVAL;
        return NULL;
    }
    errno = 0;
    if (dir->finished) return NULL;
    status = NtQueryDirectoryFile((HANDLE)_get_osfhandle(dir->fd), NULL, NULL, NULL, &io, &record,
        sizeof(record), FileNamesInformation, TRUE, NULL, !dir->started);
    dir->started = true;
    if (status == (NTSTATUS)0x80000006u) { /* STATUS_NO_MORE_FILES */
        dir->finished = true;
        return NULL;
    }
    if (status < 0) {
        path_error(RtlNtStatusToDosError(status));
        return NULL;
    }
    if (io.Information < header || io.Information > sizeof(record) || !info->FileNameLength ||
        info->FileNameLength > io.Information - header || info->FileNameLength % sizeof(WCHAR)) {
        errno = EIO;
        return NULL;
    }
    bytes = snag_utf16_to_utf8(
        info->FileName, info->FileNameLength / sizeof(WCHAR), dir->name, sizeof(dir->name) - 1u);
    if (bytes < 0) {
        if (errno == E2BIG) errno = ENAMETOOLONG;
        return NULL;
    }
    if (memchr(dir->name, '\0', (size_t)bytes)) {
        errno = EILSEQ;
        return NULL;
    }
    dir->name[bytes] = '\0';
    return dir->name;
}

int
snag_directory_close(struct snag_directory *dir)
{
    int rc;

    if (!dir) return snag_errno(EINVAL);
    rc = _close(dir->fd);
    free(dir);
    return rc;
}

static int
create_private(int dirfd, const char *path, bool relative, bool directory, int flags, bool tighten,
    int *file_fd)
{
    HANDLE token = NULL, created = NULL;
    TOKEN_USER *user = NULL;
    SECURITY_DESCRIPTOR descriptor;
    PACL acl = NULL;
    struct nt_path name;
    OBJECT_ATTRIBUTES attributes = {0};
    IO_STATUS_BLOCK io = {0};
    DWORD acl_size, close_error = 0;
    bool was_created = false;
    NTSTATUS status;
    int rc = -1, error;

    if (nt_path_init(&name, dirfd, path, relative) < 0) goto out;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        if (GetLastError() != ERROR_NO_TOKEN ||
            !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            goto native_error;
    }
    if (!(user = token_user(token))) goto out;
    acl_size = (DWORD)(sizeof(ACL) + offsetof(ACCESS_ALLOWED_ACE, SidStart)) +
               GetLengthSid(user->User.Sid);
    acl = malloc(acl_size);
    if (!acl) goto out;
    if (!InitializeAcl(acl, acl_size, ACL_REVISION) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION, CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE,
            FILE_ALL_ACCESS, user->User.Sid) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor, user->User.Sid, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
        goto native_error;
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = name.parent;
    attributes.ObjectName = &name.name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    attributes.SecurityDescriptor = &descriptor;
    DWORD access = FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;
    if (!directory) access |= FILE_GENERIC_READ | FILE_GENERIC_WRITE;
    if (tighten) access |= WRITE_DAC;
    DWORD options = (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT;
    status = NtCreateFile(&created,
        access | ((flags & _O_CREAT) ? DELETE | WRITE_DAC | WRITE_OWNER : 0), &attributes, &io,
        NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        (flags & _O_CREAT) ? FILE_CREATE : FILE_OPEN, options, NULL, 0);
    if ((flags & _O_CREAT) && !(flags & _O_EXCL) && status < 0) {
        DWORD code = RtlNtStatusToDosError(status);
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            created = NULL;
            status = NtCreateFile(&created, access, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, options, NULL,
                0);
        }
    }
    if (status < 0) {
        created = NULL;
        path_error(RtlNtStatusToDosError(status));
        goto out;
    }
    was_created = io.Information == FILE_CREATED;
    {
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(created, &info)) goto native_error;
        if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            errno = ELOOP;
            goto out;
        }
        if (!directory && info.nNumberOfLinks != 1u) {
            errno = EACCES;
            goto out;
        }
    }
    {
        PSECURITY_DESCRIPTOR actual = NULL;
        PSID actual_owner = NULL;
        PACL actual_dacl = NULL;
        DWORD code = GetSecurityInfo(created, SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &actual_owner, NULL,
            &actual_dacl, NULL, &actual);
        if (tighten && code == ERROR_SUCCESS && actual_owner && IsValidSid(actual_owner) &&
            EqualSid(actual_owner, user->User.Sid)) {
            LocalFree(actual);
            actual = NULL;
            code = SetSecurityInfo(created, SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, acl,
                NULL);
            if (code == ERROR_SUCCESS)
                code = GetSecurityInfo(created, SE_FILE_OBJECT,
                    OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &actual_owner, NULL,
                    &actual_dacl, NULL, &actual);
        }
        bool valid = code == ERROR_SUCCESS && actual_owner && IsValidSid(actual_owner) &&
                     EqualSid(actual_owner, user->User.Sid) &&
                     private_dacl(actual_dacl, actual_owner);
        if (actual) LocalFree(actual);
        if (!valid) {
            if (code != ERROR_SUCCESS)
                path_error(code);
            else
                errno = EACCES;
            goto out;
        }
    }
    if (!directory) {
        *file_fd = _open_osfhandle(
            (intptr_t)created, _O_BINARY | _O_RDWR | _O_NOINHERIT | (flags & _O_APPEND));
        if (*file_fd < 0) goto out;
        created = NULL; /* CRT descriptor now owns the handle. */
    }
    rc = 0;
    goto out;
native_error:
    path_error(GetLastError());
out:
    error = errno;
    if (rc < 0 && created && was_created) {
        FILE_DISPOSITION_INFORMATION dispose = {TRUE};
        (void)NtSetInformationFile(
            created, &io, &dispose, sizeof(dispose), FileDispositionInformation);
    }
    if (created && !CloseHandle(created)) close_error = GetLastError();
    if (token && !CloseHandle(token) && !close_error) close_error = GetLastError();
    free(user);
    free(acl);
    nt_path_free(&name);
    errno = error;
    if (rc == 0 && close_error) {
        if (file_fd && *file_fd >= 0) {
            (void)_close(*file_fd);
            *file_fd = -1;
        }
        return path_error(close_error);
    }
    return rc;
}

int
snag_mkdir_private(const char *path)
{
    return create_private(-1, path, false, true, _O_CREAT | _O_EXCL, false, NULL);
}

int
snag_mkdir_private_at(int dirfd, const char *path)
{
    return create_private(dirfd, path, true, true, _O_CREAT | _O_EXCL, false, NULL);
}

int
snag_create_private_at(int dirfd, const char *path, bool exclusive)
{
    int fd = -1;

    return create_private(
               dirfd, path, true, false, _O_CREAT | (exclusive ? _O_EXCL : 0), false, &fd) < 0
               ? -1
               : fd;
}

int
snag_open_private_append_at(int dirfd, const char *path, bool create)
{
    int fd = -1;

    return create_private(dirfd, path, true, false, _O_APPEND | (create ? _O_CREAT | _O_EXCL : 0),
               false, &fd) < 0
               ? -1
               : fd;
}

int
snag_open_history(const char *path)
{
    int fd = -1;

    return create_private(-1, path, false, false, _O_APPEND | _O_CREAT, true, &fd) < 0 ? -1 : fd;
}

void
snag_permissions_free(struct snag_permissions *permissions)
{
    if (permissions->native) LocalFree(permissions->native);
    permissions->native = NULL;
    permissions->readonly = false;
}

int
snag_permissions_capture(int fd, struct snag_permissions *out)
{
    intptr_t handle = _get_osfhandle(fd);
    PSECURITY_DESCRIPTOR descriptor = NULL;
    BY_HANDLE_FILE_INFORMATION info;

    if (handle == -1 || !out) {
        errno = out ? EBADF : EINVAL;
        return -1;
    }
    if (!GetFileInformationByHandle((HANDLE)handle, &info)) return path_error(GetLastError());
    DWORD error = GetSecurityInfo((HANDLE)handle, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, NULL,
        NULL, NULL, NULL, &descriptor);
    if (error != ERROR_SUCCESS) return path_error(error);
    snag_permissions_free(out);
    out->native = descriptor;
    out->readonly = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    return 0;
}

static bool
same_acl(PACL a, PACL b)
{
    if (!a || !b) return a == b;
    if (!IsValidAcl(a) || !IsValidAcl(b) || a->AclRevision != b->AclRevision ||
        a->AceCount != b->AceCount)
        return false;
    for (DWORD i = 0; i < a->AceCount; ++i) {
        ACE_HEADER *left, *right;
        if (!GetAce(a, i, (void **)&left) || !GetAce(b, i, (void **)&right) ||
            left->AceSize != right->AceSize || memcmp(left, right, left->AceSize))
            return false;
    }
    return true;
}

static int
permission_parts(const struct snag_permissions *permissions, PSID *owner, PSID *group, PACL *acl,
    SECURITY_DESCRIPTOR_CONTROL *control)
{
    BOOL present, defaulted;
    DWORD revision;
    PSECURITY_DESCRIPTOR descriptor = permissions->native;

    if (!descriptor || !IsValidSecurityDescriptor(descriptor)) return snag_errno(EINVAL);
    if (!GetSecurityDescriptorOwner(descriptor, owner, &defaulted) ||
        !GetSecurityDescriptorGroup(descriptor, group, &defaulted) ||
        !GetSecurityDescriptorDacl(descriptor, &present, acl, &defaulted) ||
        !GetSecurityDescriptorControl(descriptor, control, &revision))
        return path_error(GetLastError());
    return 0;
}

int
snag_permissions_match(int fd, const struct snag_permissions *permissions)
{
    struct snag_permissions current = {0};
    PSID owner, group, old_owner, old_group;
    PACL acl, old_acl;
    SECURITY_DESCRIPTOR_CONTROL control, old_control;
    const unsigned int flags = SE_DACL_PRESENT | SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED;
    int rc = -1;

    if (!permissions) return snag_errno(EINVAL);
    if (permission_parts(permissions, &old_owner, &old_group, &old_acl, &old_control) < 0 ||
        snag_permissions_capture(fd, &current) < 0)
        return -1;
    if (permission_parts(&current, &owner, &group, &acl, &control) == 0)
        rc = (owner && old_owner ? EqualSid(owner, old_owner) : owner == old_owner) &&
             (group && old_group ? EqualSid(group, old_group) : group == old_group) &&
             (control & flags) == (old_control & flags) && same_acl(acl, old_acl) &&
             current.readonly == permissions->readonly;
    int saved = errno;
    snag_permissions_free(&current);
    errno = saved;
    return rc;
}

NTSYSAPI NTSTATUS NTAPI NtSetSecurityObject(HANDLE, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR);

int
snag_permissions_apply(int fd, const struct snag_permissions *permissions)
{
    intptr_t handle = _get_osfhandle(fd);
    PSID owner, group;
    PACL acl;
    SECURITY_DESCRIPTOR_CONTROL control;
    NTSTATUS status;
    PSECURITY_DESCRIPTOR descriptor;

    if (handle == -1 || !permissions) {
        errno = permissions ? EBADF : EINVAL;
        return -1;
    }
    if (permission_parts(permissions, &owner, &group, &acl, &control) < 0) return -1;
    DWORD length = GetSecurityDescriptorLength(permissions->native);
    descriptor = malloc(length);
    if (!descriptor) return -1;
    memcpy(descriptor, permissions->native, length);
    if (!SetSecurityDescriptorControl(descriptor, SE_DACL_AUTO_INHERIT_REQ,
            (control & SE_DACL_AUTO_INHERITED) ? SE_DACL_AUTO_INHERIT_REQ : 0)) {
        DWORD error = GetLastError();
        free(descriptor);
        return path_error(error);
    }
    /* SetSecurityInfo re-inherits ACLs; retain this snapshot on the held file. */
    status = NtSetSecurityObject((HANDLE)handle,
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        descriptor);
    free(descriptor);
    if (status < 0) return path_error(RtlNtStatusToDosError(status));
    BY_HANDLE_FILE_INFORMATION info;
    FILE_BASIC_INFORMATION basic = {0};
    IO_STATUS_BLOCK io;
    if (!GetFileInformationByHandle((HANDLE)handle, &info)) return path_error(GetLastError());
    basic.FileAttributes = info.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY;
    if (permissions->readonly) basic.FileAttributes |= FILE_ATTRIBUTE_READONLY;
    if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    status = NtSetInformationFile((HANDLE)handle, &io, &basic, sizeof(basic), FileBasicInformation);
    if (status < 0) return path_error(RtlNtStatusToDosError(status));
    int match = snag_permissions_match(fd, permissions);
    if (match == 1) return 0;
    if (match == 0) errno = EACCES;
    return -1;
}

static bool
private_dacl(PACL dacl, PSID owner)
{
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    DWORD system_sid[SECURITY_MAX_SID_SIZE / sizeof(DWORD) + 1u];
    DWORD admin_sid[SECURITY_MAX_SID_SIZE / sizeof(DWORD) + 1u];
    GENERIC_MAPPING mapping = {
        FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};

    if (!dacl || !IsValidAcl(dacl) || !owner || !IsValidSid(owner) ||
        !InitializeSid(system_sid, &authority, 1u) || !InitializeSid(admin_sid, &authority, 2u))
        return false;
    *GetSidSubAuthority(system_sid, 0u) = SECURITY_LOCAL_SYSTEM_RID;
    *GetSidSubAuthority(admin_sid, 0u) = SECURITY_BUILTIN_DOMAIN_RID;
    *GetSidSubAuthority(admin_sid, 1u) = DOMAIN_ALIAS_RID_ADMINS;
    for (DWORD i = 0u; i < dacl->AceCount; ++i) {
        ACE_HEADER *header;
        ACCESS_ALLOWED_ACE *ace;
        PSID sid;
        DWORD mask;
        size_t offset = offsetof(ACCESS_ALLOWED_ACE, SidStart);

        if (!GetAce(dacl, i, (void **)&header)) return false;
        if ((header->AceFlags & INHERIT_ONLY_ACE) || header->AceType == ACCESS_DENIED_ACE_TYPE)
            continue;
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || header->AceSize < offset + 8u)
            return false;
        ace = (ACCESS_ALLOWED_ACE *)header;
        mask = ace->Mask;
        MapGenericMask(&mask, &mapping);
        if (!(mask & ~(READ_CONTROL | SYNCHRONIZE | FILE_READ_ATTRIBUTES))) continue;
        sid = &ace->SidStart;
        if (GetSidLengthRequired(*GetSidSubAuthorityCount(sid)) > header->AceSize - offset ||
            !IsValidSid(sid))
            return false;
        if (!EqualSid(sid, owner) && !EqualSid(sid, system_sid) && !EqualSid(sid, admin_sid))
            return false;
    }
    return true;
}

int
snag_fd_privacy(int fd, struct snag_file_privacy *out)
{
    struct snag_file_privacy privacy = {0};
    HANDLE process = NULL, thread = NULL;
    TOKEN_USER *real = NULL, *effective = NULL;
    PSECURITY_DESCRIPTOR descriptor = NULL;
    PSID owner = NULL;
    PACL dacl = NULL;
    intptr_t handle;
    DWORD code, close_error = 0;
    int rc = -1, error;

    if (!out) return snag_errno(EINVAL);
    handle = _get_osfhandle(fd);
    if (handle == -1) return snag_errno(EBADF);
    code = GetSecurityInfo((HANDLE)handle, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL, &dacl, NULL,
        &descriptor);
    if (code != ERROR_SUCCESS) {
        path_error(code);
        goto out;
    }
    if (!owner || !IsValidSid(owner)) {
        errno = EACCES;
        goto out;
    }
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &process)) {
        path_error(GetLastError());
        goto out;
    }
    if (!(real = token_user(process))) goto out;
    privacy.real_owner = EqualSid(owner, real->User.Sid) != 0;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread)) {
        if (!(effective = token_user(thread))) goto out;
        privacy.effective_owner = EqualSid(owner, effective->User.Sid) != 0;
    } else if (GetLastError() == ERROR_NO_TOKEN) {
        privacy.effective_owner = privacy.real_owner;
    } else {
        path_error(GetLastError());
        goto out;
    }
    privacy.private_access = private_dacl(dacl, owner);
    rc = 0;
out:
    error = errno;
    if (thread && !CloseHandle(thread)) close_error = GetLastError();
    if (process && !CloseHandle(process) && !close_error) close_error = GetLastError();
    free(real);
    free(effective);
    if (descriptor) LocalFree(descriptor);
    errno = error;
    if (rc == 0 && close_error) return path_error(close_error);
    if (rc == 0) *out = privacy;
    return rc;
}

static wchar_t *
legacy_final_path(HANDLE handle)
{
    ULONG capacity = 0;
    NTSTATUS status = NtQueryObject(handle, ObjectNameInformation, NULL, 0, &capacity);
    if (!capacity) {
        path_error(RtlNtStatusToDosError(status));
        return NULL;
    }
    if (capacity < sizeof(OBJECT_NAME_INFORMATION)) {
        errno = EIO;
        return NULL;
    }
    if (capacity >
        sizeof(OBJECT_NAME_INFORMATION) + (SNAG_PATH_MAX_BYTES + 64u) * sizeof(wchar_t)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    OBJECT_NAME_INFORMATION *info = malloc((size_t)capacity + sizeof(wchar_t));
    wchar_t *result = NULL, *device = NULL;
    if (!info) return NULL;
    status = NtQueryObject(handle, ObjectNameInformation, info, capacity, NULL);
    if (status < 0) {
        path_error(RtlNtStatusToDosError(status));
        goto out;
    }
    uintptr_t offset = (uintptr_t)info->Name.Buffer - (uintptr_t)info;
    size_t count = info->Name.Length / sizeof(wchar_t);
    if (offset < sizeof(*info) || offset > capacity || !count ||
        info->Name.Length % sizeof(wchar_t) || offset % sizeof(wchar_t) ||
        info->Name.Length > capacity - offset) {
        errno = EIO;
        goto out;
    }
    wchar_t *name = info->Name.Buffer;
    name[count] = 0;
    if (wcslen(name) != count) {
        errno = EIO;
        goto out;
    }
    const wchar_t *body = NULL;
    const wchar_t *redirectors[] = {L"\\Device\\Mup\\", L"\\Device\\LanmanRedirector\\"};
    for (size_t i = 0; i < 2u; ++i) {
        size_t len = wcslen(redirectors[i]);
        if (_wcsnicmp(name, redirectors[i], len) == 0) {
            body = name + len;
            if (*body == L';') {
                body = wcschr(body, L'\\');
                if (body) ++body;
            }
            break;
        }
    }
    wchar_t drive = 0;
    if (!body) {
        /* The first MULTI_SZ entry is the current DOS-device mapping. */
        device = malloc((SNAG_PATH_MAX_BYTES + 1u) * sizeof(*device));
        if (!device) goto out;
        size_t longest = 0;
        for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
            wchar_t dos[] = {letter, L':', 0};
            if (!QueryDosDeviceW(dos, device, SNAG_PATH_MAX_BYTES + 1u)) continue;
            size_t len = wcslen(device);
            if (len > longest && len <= count && _wcsnicmp(name, device, len) == 0 &&
                (!name[len] || name[len] == L'\\')) {
                longest = len;
                drive = letter;
                body = name + len;
            }
        }
    }
    if (!body) {
        errno = ENOTSUP;
        goto out;
    }
    size_t len = wcslen(body);
    result = malloc((len + 4u) * sizeof(*result));
    if (!result) goto out;
    result[0] = drive ? drive : L'\\';
    result[1] = drive ? L':' : L'\\';
    memcpy(result + 2u, body, (len + 1u) * sizeof(*result));
    if (drive && !len) {
        result[2] = L'\\';
        result[3] = 0;
    }
out:
    free(device);
    free(info);
    return result;
}

static wchar_t *
final_path(HANDLE handle)
{
    DWORD(WINAPI * get_path)(HANDLE, LPWSTR, DWORD, DWORD);
    FARPROC function =
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetFinalPathNameByHandleW");
    memcpy(&get_path, &function, sizeof(get_path));
    if (!get_path) return legacy_final_path(handle);
    DWORD capacity = get_path(handle, NULL, 0, 0); /* FILE_NAME_NORMALIZED */
    if (!capacity) {
        path_error(GetLastError());
        return NULL;
    }
    if (capacity > SNAG_PATH_MAX_BYTES + 9u) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    wchar_t *final = malloc(((size_t)capacity + 1u) * sizeof(*final));
    if (!final) return NULL;
    DWORD got = get_path(handle, final, capacity + 1u, 0);
    if (got && got <= capacity) return final;
    if (got)
        errno = ENAMETOOLONG;
    else
        path_error(GetLastError());
    free(final);
    return NULL;
}

char *
snag_realpath(const char *path)
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    wchar_t *wide = wide_path(path), *final = NULL;
    const wchar_t *body;
    char *result = NULL;
    size_t prefix = 0u;
    int bytes, error;

    if (!wide) return NULL;
    handle = CreateFileW(wide, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (handle == INVALID_HANDLE_VALUE) goto native_error;
    final = final_path(handle);
    if (!final) goto out;
    body = final;
    if (wcsncmp(body, L"\\\\?\\UNC\\", 8u) == 0) {
        body += 8u;
        prefix = 2u;
    } else if (wcsncmp(body, L"\\\\?\\", 4u) == 0) {
        body += 4u;
    }
    bytes = (int)snag_utf16_to_utf8(body, wcslen(body) + 1u, NULL, 0);
    if (bytes < 0) goto out;
    if ((size_t)bytes + prefix > SNAG_PATH_MAX_BYTES + 1u) {
        errno = ENAMETOOLONG;
        goto out;
    }
    result = malloc((size_t)bytes + prefix);
    if (!result) goto out;
    if (prefix) result[0] = result[1] = '/';
    if (snag_utf16_to_utf8(body, wcslen(body) + 1u, result + prefix, (size_t)bytes) < 0) {
        free(result);
        result = NULL;
        goto out;
    }
    for (char *p = result; *p; ++p)
        if (*p == '\\') *p = '/';
    if (!snag_path_root_len(result)) {
        free(result);
        result = NULL;
        errno = EIO;
    }
    goto out;
native_error:
    path_error(GetLastError());
out:
    error = errno;
    if (handle != INVALID_HANDLE_VALUE && !CloseHandle(handle) && result) {
        DWORD native_error = GetLastError();
        free(result);
        result = NULL;
        path_error(native_error);
        error = errno;
    }
    free(final);
    free(wide);
    errno = error;
    return result;
}

static bool
path_separator(unsigned char c)
{
    return c == '/' || c == '\\';
}

size_t
snag_path_root_len(const char *path)
{
    const char *p;

    if (!path || !*path) return 0u;
    if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' && path_separator((unsigned char)path[2]))
        return 3u;
    if (!path_separator((unsigned char)path[0]) || !path_separator((unsigned char)path[1]) ||
        !path[2] || path_separator((unsigned char)path[2]))
        return 0u;
    /* Device namespaces are not ordinary UNC server/share roots. */
    if ((path[2] == '.' || path[2] == '?') && path_separator((unsigned char)path[3])) return 0u;
    p = path + 2u;
    while (*p && !path_separator((unsigned char)*p)) ++p;
    if (!*p || !*++p || path_separator((unsigned char)*p)) return 0u;
    while (*p && !path_separator((unsigned char)*p)) ++p;
    return (size_t)(p - path) + (*p != '\0');
}

int
snag_char_width(uint32_t cp)
{
    if (cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return -1;
    return uc_width(cp, "UTF-8");
}

int
snag_fd_cloexec(int fd)
{
    intptr_t handle = _get_osfhandle(fd);

    if (handle == -1) return snag_errno(EBADF);
    if (SetHandleInformation((HANDLE)handle, HANDLE_FLAG_INHERIT, 0)) return 0;
    errno = GetLastError() == ERROR_INVALID_HANDLE ? EBADF : EIO;
    return -1;
}

int
snag_random_bytes(unsigned char *out, size_t len)
{
    HCRYPTPROV provider;
    bool ok = true;

    if (!len) return 0;
    if (!CryptAcquireContextW(
            &provider, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT))
        return snag_errno(EIO);
    while (len) {
        DWORD take = len > UINT32_MAX ? UINT32_MAX : (DWORD)len;
        if (!CryptGenRandom(provider, take, out)) {
            ok = false;
            break;
        }
        out += take;
        len -= take;
    }
    if (!CryptReleaseContext(provider, 0)) ok = false;
    if (!ok) errno = EIO;
    return ok ? 0 : -1;
}

uint64_t
snag_time_ms(void)
{
    FILETIME now;
    uint64_t ticks;

    GetSystemTimeAsFileTime(&now);
    ticks = ((uint64_t)now.dwHighDateTime << 32u) | now.dwLowDateTime;
    /* FILETIME counts 100 ns from 1601; callers use milliseconds from 1970. */
    return ticks < UINT64_C(116444736000000000) ? 0u
                                                : (ticks - UINT64_C(116444736000000000)) / 10000u;
}

uint64_t
snag_monotonic_ms(void)
{
    LARGE_INTEGER counter, frequency;
    uint64_t ticks, hz;

    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        !QueryPerformanceCounter(&counter) || counter.QuadPart < 0)
        return 0u;
    ticks = (uint64_t)counter.QuadPart;
    hz = (uint64_t)frequency.QuadPart;
    if (ticks / hz > UINT64_MAX / 1000u) return UINT64_MAX;
    return ticks / hz * 1000u + (uint64_t)((long double)(ticks % hz) * 1000.0L / (long double)hz);
}

int
snag_sync_file(int fd)
{
    return _commit(fd);
}

int
snag_sync_dir(int fd)
{
    intptr_t handle = _get_osfhandle(fd);
    BY_HANDLE_FILE_INFORMATION info;
    DWORD error;

    if (handle == -1) return snag_errno(EBADF);
    if (FlushFileBuffers((HANDLE)handle)) return 0;
    error = GetLastError();
    if ((error == ERROR_INVALID_FUNCTION || error == ERROR_ACCESS_DENIED ||
            error == ERROR_INVALID_HANDLE) &&
        GetFileInformationByHandle((HANDLE)handle, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        struct nt_path held = {.parent = (HANDLE)handle};
        HANDLE writer = nt_open(&held, FILE_GENERIC_WRITE,
            FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT | FILE_WRITE_THROUGH);
        if (!writer) return -1;
        BOOL flushed = FlushFileBuffers(writer);
        DWORD code = flushed ? ERROR_SUCCESS : GetLastError();
        if (!CloseHandle(writer) && code == ERROR_SUCCESS) code = GetLastError();
        if (code == ERROR_SUCCESS) return 0;
        if (code != ERROR_INVALID_FUNCTION && code != ERROR_INVALID_HANDLE &&
            code != ERROR_INVALID_PARAMETER)
            return path_error(code);
        errno = ENOTSUP;
        return 1; /* Valid directory, but this OS cannot flush it this way. */
    }
    errno = error == ERROR_INVALID_HANDLE ? EBADF : EIO;
    return -1;
}

int
snag_fsync(int fd)
{
    return snag_sync_dir(fd) == 0 ? 0 : -1;
}

#else
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#ifndef SNAJPAGENT_STATIC_UTF8
#include <wchar.h>
#include <langinfo.h>
#endif
#include <sys/stat.h>
#include <dirent.h>
#include <sys/file.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/wait.h>
#include <termios.h>
#include <pthread.h>
#if defined(__APPLE__)
#include <sys/time.h>
#if __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 101000
#define SNAG_LEGACY_MAC_AT 1
/* Optional imports retain the SDK's ABI symbol suffixes, without the
 * version-check runtime required by __builtin_available. */
extern int mac_openat(int, const char *, int, ...) __DARWIN_NOCANCEL(openat)
    __attribute__((weak_import));
extern DIR *mac_fdopendir(int) __DARWIN_ALIAS_I(fdopendir) __attribute__((weak_import));
extern int mac_fstatat(int, const char *, struct stat *, int) __DARWIN_INODE64(fstatat)
    __attribute__((weak_import));
extern int mac_unlinkat(int, const char *, int) __asm("_unlinkat") __attribute__((weak_import));
extern int mac_renameat(int, const char *, int, const char *) __asm("_renameat")
    __attribute__((weak_import));
extern int mac_linkat(int, const char *, int, const char *, int) __asm("_linkat")
    __attribute__((weak_import));
extern int mac_mkdirat(int, const char *, mode_t) __asm("_mkdirat") __attribute__((weak_import));
#define openat mac_openat
#define fdopendir mac_fdopendir
#define fstatat mac_fstatat
#define unlinkat mac_unlinkat
#define renameat mac_renameat
#define linkat mac_linkat
#define mkdirat mac_mkdirat
#endif
#if __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 101200
extern int mac_clock_gettime(clockid_t, struct timespec *) __asm("_clock_gettime")
    __attribute__((weak_import));
#define clock_gettime mac_clock_gettime
#endif
#endif
#if defined(SNAJPAGENT_LEGACY_LINUX_CLOCK)
#include <stdatomic.h>
#include <sys/syscall.h>
#endif

const char *
snag_command_shell_note(void)
{
    return "";
}

int
snag_command_finish(struct snag_buf *command)
{
    (void)command;
    return 0;
}

int
snag_command_argument(struct snag_buf *command, const char *argument)
{
    const unsigned char *p = (const unsigned char *)argument;

    if (command->len && snag_buf_putc(command, ' ') < 0) return -1;
    if (snag_buf_putc(command, '\'') < 0) return -1;
    while (*p) {
        if (*p == '\'') {
            if (snag_buf_append(command, "'\\''", 4u) < 0) return -1;
        } else if (*p == '\n' || (*p >= 0x20u && *p <= 0x7eu)) {
            if (snag_buf_putc(command, *p) < 0) return -1;
        } else {
            if (snag_buf_putc(command, '\'') < 0 ||
                snag_buf_printf(command, "\"$(printf '\\%03o')\"", (unsigned int)*p) < 0 ||
                snag_buf_putc(command, '\'') < 0)
                return -1;
        }
        ++p;
    }
    return snag_buf_putc(command, '\'');
}

char *
snag_program_path(const char *program)
{
    const char *path;
    size_t program_len;

    if (!program || !*program) {
        errno = EINVAL;
        return NULL;
    }
    program_len = strlen(program);
    if (strchr(program, '/')) {
        char *resolved = snag_realpath(program);

        if (resolved && strlen(resolved) <= SNAG_PATH_MAX_BYTES &&
            snag_utf8_valid((const unsigned char *)resolved, strlen(resolved), true))
            return resolved;
        free(resolved);
        return snag_strdup_checked(program, SNAG_PATH_MAX_BYTES);
    }
    path = getenv("PATH");
    if (path) {
        const char *start = path;

        for (;;) {
            const char *end = strchr(start, ':');
            size_t dir_len = end ? (size_t)(end - start) : strlen(start);
            const char *dir = dir_len ? start : ".";
            size_t actual_dir_len = dir_len ? dir_len : 1u;

            if (actual_dir_len <= SNAG_PATH_MAX_BYTES &&
                program_len <= SNAG_PATH_MAX_BYTES - actual_dir_len - 1u) {
                size_t size = actual_dir_len + 1u + program_len + 1u;
                char *candidate = malloc(size);

                if (candidate) {
                    char *resolved;

                    memcpy(candidate, dir, actual_dir_len);
                    candidate[actual_dir_len] = '/';
                    memcpy(candidate + actual_dir_len + 1u, program, program_len + 1u);
                    resolved = access(candidate, X_OK) == 0 ? snag_realpath(candidate) : NULL;
                    free(candidate);
                    if (resolved && strlen(resolved) <= SNAG_PATH_MAX_BYTES &&
                        snag_utf8_valid((const unsigned char *)resolved, strlen(resolved), true))
                        return resolved;
                    free(resolved);
                }
            }
            if (!end) break;
            start = end + 1u;
        }
    }
    return snag_strdup_checked(program, SNAG_PATH_MAX_BYTES);
}

char *
snag_environment(const char *name)
{
    if (!name) {
        errno = EINVAL;
        return NULL;
    }
    const char *value = getenv(name);
    if (!value) {
        errno = ENOENT;
        return NULL;
    }
    return strdup(value);
}

char *
snag_home_directory(void)
{
    return snag_environment("HOME");
}

bool
snag_environment_prefix(const char *entry, const char *prefix)
{
    return strncmp(entry, prefix, strlen(prefix)) == 0;
}

char **
snag_environment_entries(void)
{
    extern char **environ;
    size_t count = 0;
    while (environ[count]) ++count;
    char **entries = calloc(count + 1u, sizeof(*entries));
    if (!entries) return NULL;
    for (size_t i = 0; i < count; ++i)
        if (!(entries[i] = strdup(environ[i]))) {
            snag_environment_entries_free(entries);
            return NULL;
        }
    return entries;
}

#if defined(__ANDROID__)
#define SNAG_SYSTEM_SHELL "/system/bin/sh"
#else
#define SNAG_SYSTEM_SHELL "/bin/sh"
#endif

char *
snag_default_shell(void)
{
    return strdup(SNAG_SYSTEM_SHELL);
}

int
snag_hostname(char *out, size_t size)
{
    return gethostname(out, size);
}

int
snag_file_executable(const char *path)
{
    return access(path, X_OK);
}

/* Prepare an owned child environment before fork; the owner stays unchanged. */
static char **
terminal_environment(const struct snag_terminal_profile *profile)
{
    if (!snag_terminal_profile_ansi(profile)) {
        errno = ENOTSUP;
        return NULL;
    }
    char **entries = snag_environment_entries();
    if (!entries) return NULL;
    size_t count = 0u, used = 0u;
    while (entries[count]) ++count;
    static const char *const names[] = {"TERM", "STY", "TMUX", "TMUX_PANE"};
    const char *values[] = {profile->term, profile->sty, profile->tmux, profile->pane};
    char **next = realloc(entries, (count + 5u) * sizeof(*entries));
    if (!next) {
        snag_environment_entries_free(entries);
        errno = ENOMEM;
        return NULL;
    }
    entries = next;
    for (size_t i = 0u; i < count; ++i) {
        bool replaced = false;
        for (size_t j = 0u; j < 4u; ++j) {
            size_t length = strlen(names[j]);
            if (!strncmp(entries[i], names[j], length) && entries[i][length] == '=')
                replaced = true;
        }
        if (replaced)
            free(entries[i]);
        else
            entries[used++] = entries[i];
    }
    entries[used] = NULL;
    for (size_t i = 0u; i < 4u; ++i) {
        if (!values[i][0]) continue;
        size_t size = strlen(names[i]) + strlen(values[i]) + 2u;
        char *value = malloc(size);
        if (!value) {
            snag_environment_entries_free(entries);
            return NULL;
        }
        (void)snprintf(value, size, "%s=%s", names[i], values[i]);
        entries[used++] = value;
        entries[used] = NULL;
    }
    return entries;
}

/* Exclusive editor/pager ownership includes a foreground process group. The
 * pipe prevents exec/read before the parent has handed over the terminal. */
struct snag_pager {
    pid_t child, foreground;
    bool terminal, done;
    int status;
    struct termios original;
    char *path;
};

/* SIGTTOU belongs to terminal handover, not the controller's whole event loop. */
static int
external_foreground(pid_t group)
{
    sigset_t block, saved;
    sigemptyset(&block);
    sigaddset(&block, SIGTTOU);
    int error = pthread_sigmask(SIG_BLOCK, &block, &saved);
    if (error) return snag_errno(error);
    int rc = tcsetpgrp(STDIN_FILENO, group), failure = errno;
    (void)pthread_sigmask(SIG_SETMASK, &saved, NULL);
    errno = failure;
    return rc;
}

static void
external_restore(struct snag_pager *job)
{
    if (job->terminal) {
        (void)external_foreground(job->foreground);
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &job->original);
    }
}

static struct snag_pager *
external_start(const char *script, const char *path, const struct snag_terminal_profile *profile)
{
    struct snag_pager *job = calloc(1u, sizeof(*job));
    int gate[2] = {-1, -1};
    char **environment = NULL;
    if (!job) return NULL;
    job->foreground = tcgetpgrp(STDIN_FILENO);
    job->terminal = job->foreground > 0 && job->foreground == getpgrp();
    if (job->terminal && tcgetattr(STDIN_FILENO, &job->original) < 0) goto fail;
    if (job->terminal &&
        (pipe(gate) < 0 || snag_fd_cloexec(gate[0]) < 0 || snag_fd_cloexec(gate[1]) < 0))
        goto fail;
    if (profile && !(environment = terminal_environment(profile))) goto fail;
    job->child = fork();
    if (!job->child) {
        if (job->terminal) {
            unsigned char ready;
            (void)close(gate[1]);
            if (setpgid(0, 0) < 0) _exit(127);
            ssize_t count;
            do {
                count = read(gate[0], &ready, 1u);
            } while (count < 0 && errno == EINTR);
            if (count != 1) _exit(127);
            (void)close(gate[0]);
        }
        const int controls[] = {SIGINT, SIGQUIT, SIGHUP, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE};
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigemptyset(&action.sa_mask);
        for (size_t i = 0u; i < sizeof(controls) / sizeof(controls[0]); ++i)
            (void)sigaction(controls[i], &action, NULL);
        sigset_t mask;
        sigemptyset(&mask);
        (void)sigprocmask(SIG_SETMASK, &mask, NULL);
        char *const arguments[] = {
            "sh", "-c", (char *)script, "snajpagent-terminal", (char *)path, NULL};
        extern char **environ;
        execve(SNAG_SYSTEM_SHELL, arguments, environment ? environment : environ);
        _exit(127);
    }
    if (gate[0] >= 0) {
        (void)close(gate[0]);
        gate[0] = -1;
    }
    if (job->child < 0) goto fail;
    if (job->terminal) {
        if (setpgid(job->child, job->child) < 0 || external_foreground(job->child) < 0 ||
            snag_write_full(gate[1], "r", 1u) < 0)
            goto fail;
        (void)close(gate[1]);
    }
    snag_environment_entries_free(environment);
    return job;
fail: {
    int failure = errno;
    if (gate[0] >= 0) (void)close(gate[0]);
    if (gate[1] >= 0) (void)close(gate[1]);
    snag_environment_entries_free(environment);
    if (job->child > 0) {
        (void)kill(job->child, SIGKILL);
        while (waitpid(job->child, NULL, 0) < 0 && errno == EINTR) {
        }
        external_restore(job);
    }
    free(job);
    errno = failure;
    return NULL;
}
}

int
snag_pager_poll(struct snag_pager *job, bool *shown, int (*suspend)(void *), void *opaque)
{
    *shown = false;
    if (!job->done) {
        pid_t got = waitpid(job->child, &job->status, WUNTRACED | WNOHANG);
        if (got < 0) {
            int failure = errno;
            if (failure == ECHILD) {
                job->done = true;
                external_restore(job);
            }
            return failure == EINTR ? 0 : snag_errno(failure);
        }
        if (!got) return 0;
        if (WIFSTOPPED(job->status)) {
            struct termios stopped;
            bool modes = job->terminal && tcgetattr(STDIN_FILENO, &stopped) == 0;
            external_restore(job);
            if (suspend)
                (void)suspend(opaque);
            else
                (void)raise(SIGTSTP);
            if (modes) (void)tcsetattr(STDIN_FILENO, TCSANOW, &stopped);
            if (job->terminal) (void)external_foreground(job->child);
            (void)kill(job->terminal ? -job->child : job->child, SIGCONT);
            return 0;
        }
        job->done = true;
        external_restore(job);
    }
    *shown = !WIFEXITED(job->status) ||
             (WEXITSTATUS(job->status) != 126 && WEXITSTATUS(job->status) != 127);
    return 1;
}

void
snag_pager_close(struct snag_pager *job)
{
    if (!job) return;
    if (!job->done) {
        (void)kill(job->terminal ? -job->child : job->child, SIGKILL);
        while (waitpid(job->child, NULL, 0) < 0 && errno == EINTR) {
        }
        external_restore(job);
    }
    if (job->path) (void)unlink(job->path);
    free(job->path);
    free(job);
}

static int
external_wait(struct snag_pager *job, bool *shown, void (*service)(void *), int (*suspend)(void *),
    void *opaque)
{
    int rc;
    while ((rc = snag_pager_poll(job, shown, suspend, opaque)) == 0) {
        if (service) service(opaque);
        (void)snag_sleep_ms(25u);
    }
    return rc < 0 ? -1 : 0;
}

int
snag_editor_run(const char *path, bool *success, void (*service)(void *), int (*suspend)(void *),
    void *opaque, const struct snag_terminal_profile *profile)
{
    const char *editor = getenv("EDITOR");
    *success = false;
    if (!editor || !*editor) return snag_errno(ENOENT);
    struct snag_pager *job = external_start("exec $EDITOR \"$1\"", path, profile);
    if (!job) return -1;
    bool shown;
    int rc = external_wait(job, &shown, service, suspend, opaque);
    if (!rc) *success = WIFEXITED(job->status) && WEXITSTATUS(job->status) == 0;
    int failure = errno;
    snag_pager_close(job);
    errno = failure;
    return rc;
}

const char *
snag_default_pager(void)
{
    char *path = snag_program_path("less");
    snag_file_info info;
    bool available = path && snag_path_root_len(path) && snag_stat(path, &info) == 0 &&
                     S_ISREG(info.st_mode) && snag_file_executable(path) == 0;
    free(path);
    return available ? "less -FX" : NULL;
}

/* A pager command may place %s where the quoted path goes; without it the path
 * is appended. *shown is false when the command could not start. */
static struct snag_pager *
pager_start_file(const char *command, const char *path, const struct snag_terminal_profile *profile)
{
    char *quoted = NULL, *script = NULL;
    size_t quoted_length = 2u, script_length, at = 0u, occurrences = 0u;
    struct snag_pager *job = NULL;
    for (const char *p = path; *p; ++p) quoted_length += *p == '\'' ? 4u : 1u;
    if (!(quoted = malloc(quoted_length + 1u))) goto out;
    at = 0u;
    quoted[at++] = '\'';
    for (const char *p = path; *p; ++p) {
        if (*p == '\'') {
            memcpy(quoted + at, "'\\''", 4u);
            at += 4u;
        } else {
            quoted[at++] = *p;
        }
    }
    quoted[at++] = '\'';
    quoted[at] = '\0';
    for (const char *p = command; (p = strstr(p, "%s")) != NULL; p += 2) ++occurrences;
    script_length = strlen(command) + (occurrences + 1u) * quoted_length + 2u;
    if (!(script = malloc(script_length))) goto out;
    at = 0u;
    if (occurrences) {
        for (const char *p = command; *p;) {
            if (p[0] == '%' && p[1] == 's') {
                memcpy(script + at, quoted, quoted_length);
                at += quoted_length;
                p += 2;
            } else {
                script[at++] = *p++;
            }
        }
        script[at] = '\0';
    } else {
        int written = snprintf(script, script_length, "%s %s", command, quoted);
        if (written < 0 || (size_t)written >= script_length) goto out;
    }
    job = external_start(script, NULL, profile);
out: {
    int saved = errno;
    free(quoted);
    free(script);
    errno = saved;
}
    return job;
}

struct snag_pager *
snag_pager_start(const char *command, const char *file, const char *text, size_t length,
    const struct snag_terminal_profile *profile)
{
    if (file) return pager_start_file(command, file, profile);
    char *path = NULL;
    const char *directory = getenv("TMPDIR");
    struct snag_pager *job = NULL;
    int fd = -1;
    if (!directory || !*directory) directory = "/tmp";
    size_t path_size = strlen(directory) + sizeof("/snajpagent-pager-XXXXXX");
    if (!(path = malloc(path_size))) goto out;
    (void)snprintf(path, path_size, "%s/snajpagent-pager-XXXXXX", directory);
    if ((fd = mkstemp(path)) < 0) goto out;
    if (snag_write_full(fd, text, length) < 0) goto out;
    if (close(fd) < 0) {
        fd = -1;
        goto out;
    }
    fd = -1;
    job = pager_start_file(command, path, profile);
    if (job) {
        job->path = path;
        path = NULL;
    }
out: {
    int failure = errno;
    if (fd >= 0) (void)close(fd);
    if (path) (void)unlink(path);
    free(path);
    errno = failure;
    return job;
}
}

int
snag_pager_file(const char *command, const char *path, bool *shown, void (*service)(void *),
    int (*suspend)(void *), void *opaque, const struct snag_terminal_profile *profile)
{
    *shown = false;
    struct snag_pager *job = snag_pager_start(command, path, NULL, 0u, profile);
    if (!job) return -1;
    int rc = external_wait(job, shown, service, suspend, opaque), failure = errno;
    snag_pager_close(job);
    errno = failure;
    return rc;
}

int
snag_pager_show(const char *command, const char *text, size_t length, bool *shown,
    void (*service)(void *), int (*suspend)(void *), void *opaque,
    const struct snag_terminal_profile *profile)
{
    *shown = false;
    struct snag_pager *job = snag_pager_start(command, NULL, text, length, profile);
    if (!job) return -1;
    int rc = external_wait(job, shown, service, suspend, opaque), failure = errno;
    snag_pager_close(job);
    errno = failure;
    return rc;
}

int
snag_isatty(int fd)
{
    return isatty(fd);
}

int
snag_sleep_ms(unsigned int milliseconds)
{
    if (milliseconds > INT_MAX) return snag_errno(EINVAL);
    return poll(NULL, 0, (int)milliseconds);
}

void
snag_ignore_sigpipe(void)
{
    (void)signal(SIGPIPE, SIG_IGN);
}

#ifdef SNAJPAGENT_LEGACY_BSD_JOIN
#include <pthread.h>
int __real_pthread_join(pthread_t thread, void **result);

int
__wrap_pthread_join(pthread_t thread, void **result)
{
    if (pthread_equal(thread, pthread_self())) return EDEADLK;
    /* 5.1 libc_r can lose the live thread's join notification. Its kill(0)
     * checks the active list only; join retains ownership of the dead entry. */
    int rc;
    while ((rc = pthread_kill(thread, 0)) == 0) (void)snag_sleep_ms(1u);
    return rc == ESRCH ? __real_pthread_join(thread, result) : rc;
}
#endif

bool
snag_text_locale_init(void)
{
#ifdef SNAJPAGENT_STATIC_UTF8
    /* UTF-8 decoding, regex and width use the static Unicode libraries. */
    return setlocale(LC_CTYPE, "C") != NULL;
#elif defined(__ANDROID__)
    /* Bionic has built-in UTF-8; nl_langinfo requires Android API26. */
    return setlocale(LC_CTYPE, "C.UTF-8") != NULL;
#else
    const char *locale = setlocale(LC_CTYPE, "");
    const char *codeset = locale ? nl_langinfo(CODESET) : NULL;

    return codeset && (!strcasecmp(codeset, "UTF-8") || !strcasecmp(codeset, "UTF8"));
#endif
}

int64_t
snag_seek(int fd, int64_t offset, int whence)
{
    if ((int64_t)(off_t)offset != offset) return snag_errno(EOVERFLOW);
    return lseek(fd, (off_t)offset, whence);
}

int
snag_truncate(int fd, int64_t size)
{
    if (size < 0) return snag_errno(EINVAL);
    if ((int64_t)(off_t)size != size) return snag_errno(EOVERFLOW);
    return ftruncate(fd, (off_t)size);
}

ssize_t
snag_pread(int fd, void *buffer, size_t size, int64_t offset)
{
    if (offset < 0) return snag_errno(EINVAL);
    if ((int64_t)(off_t)offset != offset) return snag_errno(EOVERFLOW);
    return pread(fd, buffer, size, (off_t)offset);
}

int
snag_directory_lock_acquire(int fd, struct snag_directory_lock *lock)
{
    struct stat st;

    if (!lock || lock->fd >= 0) return snag_errno(EINVAL);
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISDIR(st.st_mode)) return snag_errno(ENOTDIR);
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) return -1;
    lock->fd = fd;
    return 0;
}

int
snag_directory_lock_release(struct snag_directory_lock *lock)
{
    int rc = lock->fd < 0 ? 0 : flock(lock->fd, LOCK_UN);

    lock->fd = -1;
    return rc;
}

#ifdef SNAG_LEGACY_BSD_AT
#include <pthread.h>

/* Old BSD has neither at-family calls nor an fd-to-path query. Retain paths
 * for managed directory descriptors; prune closed/reused fds on each access.
 * Identity checks fail closed, but pathname operations still have an external
 * rename race. Moves to a different parent require reopening the directory. */
struct legacy_directory_path {
    struct legacy_directory_path *next;
    int fd;
    dev_t device;
    ino_t inode;
    char *path;
};
static struct legacy_directory_path *legacy_paths;
static pthread_mutex_t legacy_paths_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
legacy_same_directory(const struct stat *st, dev_t device, ino_t inode)
{
    return S_ISDIR(st->st_mode) && st->st_dev == device && st->st_ino == inode;
}

static void
legacy_paths_prune(void)
{
    struct legacy_directory_path **at = &legacy_paths;
    while (*at) {
        struct legacy_directory_path *entry = *at;
        struct stat st;
        if (fstat(entry->fd, &st) < 0 || !legacy_same_directory(&st, entry->device, entry->inode)) {
            *at = entry->next;
            free(entry->path);
            free(entry);
        } else {
            at = &entry->next;
        }
    }
}

static int
legacy_remember_directory(int fd, const char *path)
{
    struct stat held, linked;
    char canonical[PATH_MAX];
    if (fstat(fd, &held) < 0) return -1;
    if (!S_ISDIR(held.st_mode)) return 0;
    if (!realpath(path, canonical) || lstat(canonical, &linked) < 0) return -1;
    if (!legacy_same_directory(&linked, held.st_dev, held.st_ino)) return snag_errno(ESTALE);
    char *copy = strdup(canonical);
    if (!copy) return -1;
    (void)pthread_mutex_lock(&legacy_paths_lock);
    legacy_paths_prune();
    struct legacy_directory_path *entry = legacy_paths;
    while (entry && entry->fd != fd) entry = entry->next;
    if (!entry) {
        entry = calloc(1u, sizeof(*entry));
        if (entry) {
            entry->next = legacy_paths;
            legacy_paths = entry;
        }
    }
    if (entry) {
        free(entry->path);
        entry->path = copy;
        entry->fd = fd;
        entry->device = held.st_dev;
        entry->inode = held.st_ino;
    } else {
        free(copy);
    }
    (void)pthread_mutex_unlock(&legacy_paths_lock);
    return entry ? 0 : -1;
}

static int
legacy_directory_path(int fd, char out[PATH_MAX])
{
    int rc = -1, error = ESTALE;
    struct stat linked;
    (void)pthread_mutex_lock(&legacy_paths_lock);
    legacy_paths_prune();
    struct legacy_directory_path *entry = legacy_paths;
    while (entry && entry->fd != fd) entry = entry->next;
    if (!entry) goto done;
    if (lstat(entry->path, &linked) == 0 &&
        legacy_same_directory(&linked, entry->device, entry->inode)) {
        (void)snprintf(out, PATH_MAX, "%s", entry->path);
        rc = 0;
        goto done;
    }
    /* Recover a same-parent rename without following a replacement symlink. */
    (void)snprintf(out, PATH_MAX, "%s", entry->path);
    char *leaf = strrchr(out, '/');
    size_t prefix = (size_t)(leaf - out) + 1u;
    out[prefix] = '\0';
    DIR *parent = opendir(out);
    if (!parent) goto done;
    struct dirent *name;
    while ((name = readdir(parent))) {
        if (!strcmp(name->d_name, ".") || !strcmp(name->d_name, "..")) continue;
        int n = snprintf(out + prefix, PATH_MAX - prefix, "%s", name->d_name);
        if (n < 0 || (size_t)n >= PATH_MAX - prefix || lstat(out, &linked) < 0 ||
            !legacy_same_directory(&linked, entry->device, entry->inode))
            continue;
        char *copy = strdup(out);
        if (copy) {
            free(entry->path);
            entry->path = copy;
            rc = 0;
        } else {
            error = ENOMEM;
        }
        break;
    }
    (void)closedir(parent);
done:
    (void)pthread_mutex_unlock(&legacy_paths_lock);
    if (rc < 0) errno = error;
    return rc;
}
#endif

#if defined(__linux__) || defined(SNAG_LEGACY_MAC_AT) || defined(SNAG_LEGACY_BSD_AT)
/* Never change cwd in the threaded process. Darwin's pathname fallback has
 * an external rename race; Linux procfs follows the held directory itself. */
static const char *
legacy_at_path(int dirfd, const char *path, char out[PATH_MAX])
{
    struct stat held, linked;

    if (!*path) {
        errno = ENOENT;
        return NULL;
    }
    if (*path == '/' || dirfd == AT_FDCWD) return path;
    if (fstat(dirfd, &held) < 0) return NULL;
    if (!S_ISDIR(held.st_mode)) {
        errno = ENOTDIR;
        return NULL;
    }
#if defined(__APPLE__) || defined(SNAG_LEGACY_BSD_AT)
#ifdef SNAG_LEGACY_BSD_AT
    if (legacy_directory_path(dirfd, out) < 0)
#else
    if (fcntl(dirfd, F_GETPATH, out) < 0)
#endif
        return NULL;
    size_t prefix = 0;
    while (prefix < PATH_MAX && out[prefix]) ++prefix;
    if (!prefix || prefix >= PATH_MAX || out[0] != '/') {
        errno = ENAMETOOLONG;
        return NULL;
    }
#else
    int prefix = snprintf(out, PATH_MAX, "/proc/self/fd/%d", dirfd);
    if (prefix < 0 || prefix >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
#endif
    if (stat(out, &linked) < 0) return NULL;
    if (held.st_dev != linked.st_dev || held.st_ino != linked.st_ino || !S_ISDIR(linked.st_mode)) {
        errno = ESTALE;
        return NULL;
    }
    int length = snprintf(out + prefix, PATH_MAX - (size_t)prefix, "/%s", path);
    if (length < 0 || (size_t)length >= PATH_MAX - (size_t)prefix) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return out;
}
#endif

static int
open_at(int dirfd, const char *path, int flags, mode_t mode)
{
    /* Absolute names ignore the parent descriptor, including invalid ones. */
    dirfd = *path == '/' ? AT_FDCWD : dirfd;
#ifdef SNAG_LEGACY_MAC_AT
    int fd;
    if (openat != NULL) {
        fd = openat(dirfd, path, flags, mode);
    } else {
        char resolved[PATH_MAX];
        const char *legacy = legacy_at_path(dirfd, path, resolved);
        if (!legacy) return -1;
        fd = open(legacy, flags, mode);
    }
#elif defined(SNAG_LEGACY_BSD_AT)
    char resolved[PATH_MAX];
    const char *legacy = legacy_at_path(dirfd, path, resolved);
    if (!legacy) return -1;
    int fd = open(legacy, flags, mode);
    if (fd >= 0 && legacy_remember_directory(fd, legacy) < 0) {
        int error = errno;
        (void)close(fd);
        return snag_errno(error);
    }
#else
    int fd = openat(dirfd, path, flags, mode);
#endif
#if defined(__linux__)
    if (fd < 0 && errno == ENOSYS) {
        char resolved[PATH_MAX];
        const char *legacy = legacy_at_path(dirfd, path, resolved);
        if (!legacy) return -1;
        fd = open(legacy, flags, mode);
    }
#endif
#if defined(__linux__) || defined(SNAG_LEGACY_MAC_AT) || defined(SNAG_LEGACY_BSD_AT)
    /* Older kernels can ignore O_CLOEXEC, even when openat exists.
     * This cannot make the legacy open/exec race atomic. */
    if (fd >= 0 && snag_fd_cloexec(fd) < 0) {
        int error = errno;
        (void)close(fd);
        return snag_errno(error);
    }
#endif
    return fd;
}

static int
open_read(int dirfd, const char *path, bool directory)
{
    int fd = open_at(dirfd, path,
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (directory ? O_DIRECTORY : 0), 0);
    struct stat st;
    int error, rc;

    if (fd < 0) return -1;
    rc = fstat(fd, &st);
    if (rc == 0 && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)))
        return fd;
    error = rc < 0 ? errno : directory ? ENOTDIR : EACCES;
    (void)close(fd);
    return snag_errno(error);
}

int
snag_open_read(const char *path, bool directory)
{
    return open_read(AT_FDCWD, path, directory);
}

int
snag_open_secret_file(const char *path)
{
    return open_at(AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
}

int
snag_dup_read(int fd)
{
    int copy;

#ifdef F_DUPFD_CLOEXEC
    copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy >= 0 || (errno != EINVAL && errno != ENOSYS)) return copy;
#endif
    /* Old kernels cannot duplicate and set close-on-exec atomically. */
    copy = fcntl(fd, F_DUPFD, 0);
    if (copy >= 0 && snag_fd_cloexec(copy) < 0) {
        int error = errno;
        (void)close(copy);
        return snag_errno(error);
    }
#ifdef SNAG_LEGACY_BSD_AT
    if (copy >= 0) {
        struct stat st;
        char path[PATH_MAX];
        if (fstat(copy, &st) < 0 ||
            (S_ISDIR(st.st_mode) && (legacy_directory_path(fd, path) < 0 ||
                                        legacy_remember_directory(copy, path) < 0))) {
            int error = errno;
            (void)close(copy);
            return snag_errno(error);
        }
    }
#endif
    return copy;
}

struct tm *
snag_localtime(const time_t *seconds, struct tm *out)
{
    return localtime_r(seconds, out);
}

struct tm *
snag_gmtime(const time_t *seconds, struct tm *out)
{
    return gmtime_r(seconds, out);
}

int
snag_open_read_at(int dirfd, const char *path, bool directory)
{
    return open_read(dirfd, path, directory);
}

int
snag_open_read_security_at(int dirfd, const char *path, bool directory)
{
    return open_read(dirfd, path, directory);
}

int
snag_lock_file(int fd, bool wait)
{
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int rc = fcntl(fd, wait ? F_SETLKW : F_SETLK, &lock);

    if (rc < 0 && errno == EACCES) errno = EAGAIN;
    return rc;
}

void
snag_path_slashes(char *path)
{
    (void)path;
}

struct snag_directory {
    DIR *native;
    int held_fd;
};

struct snag_directory *
snag_directory_open(int fd)
{
    struct snag_directory *dir = malloc(sizeof(*dir));

    if (!dir) return NULL;
    dir->held_fd = -1;
#if defined(SNAG_LEGACY_MAC_AT) || defined(SNAG_LEGACY_BSD_AT)
#ifdef SNAG_LEGACY_MAC_AT
    if (fdopendir != NULL) {
        dir->native = fdopendir(fd);
    } else
#endif
    {
        char resolved[PATH_MAX];
        const char *path = legacy_at_path(fd, ".", resolved);
        struct stat held, opened;
        dir->native = path ? opendir(path) : NULL;
        if (dir->native) {
            int error = 0;
            /* The pre-10.8 SDK supplies dirfd as an inline statement expression. */
            __extension__ int native_fd = dirfd(dir->native);
            if (fstat(fd, &held) < 0 || fstat(native_fd, &opened) < 0)
                error = errno;
            else if (held.st_dev != opened.st_dev || held.st_ino != opened.st_ino)
                error = ESTALE;
            else
                dir->held_fd = fd;
            if (error) {
                (void)closedir(dir->native);
                dir->native = NULL;
                errno = error;
            }
        }
    }
#elif defined(__FreeBSD__) && __FreeBSD__ < 10
    /* This libc closes fd even on failure; preserve the caller's ownership. */
    int copy = snag_dup_read(fd);
    dir->native = copy < 0 ? NULL : fdopendir(copy);
    if (dir->native) dir->held_fd = fd;
#else
    dir->native = fdopendir(fd);
#endif
    if (!dir->native) {
        int error = errno;
        free(dir);
        errno = error;
        return NULL;
    }
    return dir;
}

const char *
snag_directory_next(struct snag_directory *dir)
{
    struct dirent *entry;

    if (!dir) {
        errno = EINVAL;
        return NULL;
    }
    errno = 0;
    entry = readdir(dir->native);
    return entry ? entry->d_name : NULL;
}

int
snag_directory_close(struct snag_directory *dir)
{
    int rc;

    if (!dir) return snag_errno(EINVAL);
    rc = closedir(dir->native);
    int error = errno;
    if (dir->held_fd >= 0 && close(dir->held_fd) < 0 && rc == 0) {
        rc = -1;
        error = errno;
    }
    free(dir);
    errno = error;
    return rc;
}

int
snag_fstat(int fd, snag_file_info *out)
{
    return fstat(fd, out);
}

int
snag_stat(const char *path, snag_file_info *out)
{
    return stat(path, out);
}

int
snag_cwd_probe(const char *path)
{
    int channel[2];
    if (pipe(channel) < 0) return -1;
    if (snag_fd_cloexec(channel[0]) < 0 || snag_fd_cloexec(channel[1]) < 0) {
        int failure = errno;
        (void)close(channel[0]);
        (void)close(channel[1]);
        return snag_errno(failure);
    }
    pid_t child = fork();
    if (!child) {
        /* Only async-signal-safe calls: the parent may have other threads.
         * A stalled network mount must never block the controller itself. */
        struct stat info;
        int failure = stat(path, &info) < 0 ? errno :
            !S_ISDIR(info.st_mode) ? ENOTDIR : access(path, X_OK) < 0 ? errno : 0;
        (void)close(channel[0]);
        ssize_t written;
        do {
            written = write(channel[1], &failure, sizeof(failure));
        } while (written < 0 && errno == EINTR);
        _exit(written == sizeof(failure) ? 0 : 1);
    }
    int failure = errno;
    (void)close(channel[1]);
    if (child < 0) {
        (void)close(channel[0]);
        return snag_errno(failure);
    }
    uint64_t deadline = snag_monotonic_ms() + 1000u;
    struct pollfd ready = {.fd = channel[0], .events = POLLIN};
    int result = ETIMEDOUT;
    for (;;) {
        uint64_t now = snag_monotonic_ms();
        if (now >= deadline) break;
        int rc = poll(&ready, 1u, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) { failure = errno; result = -1; break; }
        if (!rc) break;
        if (read(channel[0], &result, sizeof(result)) != sizeof(result)) {
            failure = EIO;
            result = -1;
        }
        break;
    }
    (void)close(channel[0]);
    (void)kill(child, SIGKILL);
    while (waitpid(child, NULL, 0) < 0) {
        if (errno == EINTR) continue;
        failure = errno;
        result = -1;
        break;
    }
    if (result < 0) errno = failure;
    return result;
}

int
snag_lstat(const char *path, snag_file_info *out)
{
    return lstat(path, out);
}

/* Try the modern *at(2) call, then fall back to the legacy path on ENOSYS. */
#ifdef SNAG_LEGACY_MAC_AT
#define SNAG_AT_DIRECT(fn, args)                                                                   \
    do {                                                                                           \
        if ((fn) != NULL) return (fn)args;                                                         \
    } while (0)
#elif defined(SNAG_LEGACY_BSD_AT)
#define SNAG_AT_DIRECT(fn, args)                                                                   \
    do {                                                                                           \
    } while (0)
#elif defined(__linux__)
#define SNAG_AT_DIRECT(fn, args)                                                                   \
    do {                                                                                           \
        int rc_ = (fn)args;                                                                        \
        if (rc_ >= 0 || errno != ENOSYS) return rc_;                                               \
    } while (0)
#else
#define SNAG_AT_DIRECT(fn, args)                                                                   \
    do {                                                                                           \
        return (fn)args;                                                                           \
    } while (0)
#endif

#if defined(__linux__) || defined(SNAG_LEGACY_MAC_AT) || defined(SNAG_LEGACY_BSD_AT)
#define SNAG_AT_LEGACY(expr)                                                                       \
    do {                                                                                           \
        char resolved_[PATH_MAX];                                                                  \
        const char *legacy_ = legacy_at_path(dirfd, path, resolved_);                              \
        return legacy_ ? (expr) : -1;                                                              \
    } while (0)
#define SNAG_AT_LEGACY2(expr)                                                                      \
    do {                                                                                           \
        char source_[PATH_MAX], destination_[PATH_MAX];                                            \
        const char *old_ = legacy_at_path(from_dir, from, source_);                                \
        const char *next_ = old_ ? legacy_at_path(to_dir, to, destination_) : NULL;                \
        return next_ ? (expr) : -1;                                                                \
    } while (0)
#else
#define SNAG_AT_LEGACY(expr)                                                                       \
    do {                                                                                           \
    } while (0)
#define SNAG_AT_LEGACY2(expr)                                                                      \
    do {                                                                                           \
    } while (0)
#endif

int
snag_lstat_at(int dirfd, const char *path, snag_file_info *out)
{
    dirfd = *path == '/' ? AT_FDCWD : dirfd;
    SNAG_AT_DIRECT(fstatat, (dirfd, path, out, AT_SYMLINK_NOFOLLOW));
    SNAG_AT_LEGACY(lstat(legacy_, out));
}

int
snag_unlink_at(int dirfd, const char *path, bool directory)
{
    dirfd = *path == '/' ? AT_FDCWD : dirfd;
    SNAG_AT_DIRECT(unlinkat, (dirfd, path, directory ? AT_REMOVEDIR : 0));
    SNAG_AT_LEGACY(directory ? rmdir(legacy_) : unlink(legacy_));
}

int
snag_rename_at(int from_dir, const char *from, int to_dir, const char *to)
{
    from_dir = *from == '/' ? AT_FDCWD : from_dir;
    to_dir = *to == '/' ? AT_FDCWD : to_dir;
    SNAG_AT_DIRECT(renameat, (from_dir, from, to_dir, to));
    SNAG_AT_LEGACY2(rename(old_, next_));
}

int
snag_link_at(int from_dir, const char *from, int to_dir, const char *to)
{
    from_dir = *from == '/' ? AT_FDCWD : from_dir;
    to_dir = *to == '/' ? AT_FDCWD : to_dir;
    SNAG_AT_DIRECT(linkat, (from_dir, from, to_dir, to, 0));
    SNAG_AT_LEGACY2(link(old_, next_));
}

int
snag_create_output_at(int dirfd, const char *path)
{
    return open_at(dirfd, path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
}

int
snag_mkdir_private(const char *path)
{
    return mkdir(path, 0700);
}

int
snag_mkdir_private_at(int dirfd, const char *path)
{
    dirfd = *path == '/' ? AT_FDCWD : dirfd;
    SNAG_AT_DIRECT(mkdirat, (dirfd, path, 0700));
    SNAG_AT_LEGACY(mkdir(legacy_, 0700));
}

static int
open_private(int dirfd, const char *path, int flags, bool tighten)
{
    struct stat st;
    struct snag_file_privacy privacy;
    int fd = open_at(dirfd, path, O_RDWR | O_CLOEXEC | O_NOFOLLOW | flags, 0600);

    if (fd < 0) return -1;
    /* An exclusive private stage must remain usable even with a restrictive umask. */
    if ((flags & O_EXCL) && fchmod(fd, 0600) < 0) {
        int saved = errno;
        (void)close(fd);
        return snag_errno(saved);
    }
    if (fstat(fd, &st) < 0 || snag_fd_privacy(fd, &privacy) < 0 || !S_ISREG(st.st_mode) ||
        st.st_nlink != 1u || !privacy.effective_owner || (!tighten && !privacy.private_access)) {
        (void)close(fd);
        return snag_errno(EACCES);
    }
    if (tighten && fchmod(fd, 0600) < 0) {
        int saved = errno;
        (void)close(fd);
        return snag_errno(saved);
    }
    return fd;
}

int
snag_create_private_at(int dirfd, const char *path, bool exclusive)
{
    return open_private(dirfd, path, O_CREAT | (exclusive ? O_EXCL : 0), false);
}

int
snag_open_private_append_at(int dirfd, const char *path, bool create)
{
    return open_private(dirfd, path, O_APPEND | (create ? O_CREAT | O_EXCL : 0), false);
}

int
snag_open_history(const char *path)
{
    return open_private(AT_FDCWD, path, O_APPEND | O_CREAT, true);
}

int
snag_fd_privacy(int fd, struct snag_file_privacy *out)
{
    struct stat st;

    if (!out) return snag_errno(EINVAL);
    if (fstat(fd, &st) < 0) return -1;
    out->real_owner = st.st_uid == getuid();
    out->effective_owner = st.st_uid == geteuid();
    out->private_access = !(st.st_mode & 077u);
    return 0;
}

void
snag_permissions_free(struct snag_permissions *permissions)
{
    permissions->mode = 0;
}

int
snag_permissions_capture(int fd, struct snag_permissions *out)
{
    struct stat st;

    if (!out) return snag_errno(EINVAL);
    if (fstat(fd, &st) < 0) return -1;
    out->mode = st.st_mode & 07777u;
    return 0;
}

int
snag_permissions_match(int fd, const struct snag_permissions *permissions)
{
    struct snag_permissions current = {0};

    if (!permissions) return snag_errno(EINVAL);
    if (snag_permissions_capture(fd, &current) < 0) return -1;
    return current.mode == permissions->mode;
}

int
snag_permissions_apply(int fd, const struct snag_permissions *permissions)
{
    if (!permissions) return snag_errno(EINVAL);
    if (fchmod(fd, permissions->mode) < 0) return -1;
    int match = snag_permissions_match(fd, permissions);
    if (match == 1) return 0;
    if (match == 0) errno = EACCES;
    return -1;
}

char *
snag_realpath(const char *path)
{
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
#ifdef SNAG_LEGACY_BSD_AT
    /* Old libc accepts empty/missing paths and requires an output buffer.
     * Check the original traversal before normalizing away dot components. */
    struct stat st;
    char resolved[PATH_MAX];
    if (stat(path, &st) < 0) return NULL;
    return realpath(path, resolved) ? strdup(resolved) : NULL;
#else
    return realpath(path, NULL);
#endif
}

size_t
snag_path_root_len(const char *path)
{
    return path && path[0] == '/' ? 1u : 0u;
}

int
snag_char_width(uint32_t cp)
{
    if (cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return -1;
#if defined(SNAJPAGENT_STATIC_UTF8) || defined(__ANDROID__)
    return uc_width(cp, "UTF-8");
#else
    return cp <= (uint32_t)WCHAR_MAX ? wcwidth((wchar_t)cp) : -1;
#endif
}

int
snag_fd_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);

    return flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0 ? -1 : 0;
}

int
snag_random_bytes(unsigned char *out, size_t len)
{
    size_t done = 0;
    int fd;

    if (!len) return 0;
#if defined(__FreeBSD__)
    /* FreeBSD's urandom is a symlink; open its kernel device directly. */
    fd = open("/dev/random", O_RDONLY
#else
    fd = open("/dev/urandom", O_RDONLY
#endif
#ifdef O_CLOEXEC
                                 | O_CLOEXEC
#endif
#ifdef O_NOFOLLOW
                                 | O_NOFOLLOW
#endif
    );
    if (fd < 0) return -1;
    while (done < len) {
        size_t take = len - done > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : len - done;
        ssize_t n = read(fd, out + done, take);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        int error = n == 0 ? EIO : errno;
        (void)close(fd);
        return snag_errno(error);
    }
    return close(fd);
}

#if defined(SNAJPAGENT_LEGACY_LINUX_CLOCK)
/* Linked only by the legacy Linux target, including its static dependencies. */
int __real_clock_gettime(clockid_t clock, struct timespec *out);
static _Atomic uint64_t legacy_clock_ticks;

static int
legacy_monotonic(struct timespec *out)
{
    const uint64_t initialized = UINT64_C(1) << 63;
    char record[64];
    int fd = open_at(AT_FDCWD, "/proc/uptime", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);
    if (fd < 0) return -1;
    ssize_t n;
    do {
        n = read(fd, record, sizeof(record));
    } while (n < 0 && errno == EINTR);
    int error = errno;
    (void)close(fd);
    if (n < 0) return snag_errno(error);
    char *p = record, *end = record + n;
    uint64_t ticks = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned int digit = (unsigned int)(*p++ - '0');
        if (ticks > ((initialized - 1u) / 100u - digit) / 10u) return snag_errno(EOVERFLOW);
        ticks = ticks * 10u + digit;
    }
    if (p == record || end - p < 4 || p[0] != '.' || p[1] < '0' || p[1] > '9' || p[2] < '0' ||
        p[2] > '9' || p[3] != ' ')
        return snag_errno(EIO);
    ticks = ticks * 100u + (unsigned int)(p[1] - '0') * 10u + (unsigned int)(p[2] - '0');
    if (ticks >= initialized) return snag_errno(EOVERFLOW);
    uint64_t observed = atomic_load_explicit(&legacy_clock_ticks, memory_order_relaxed);
    for (;;) {
        uint64_t next = ticks;
        if (observed & initialized) {
            uint64_t previous = observed & ~initialized;
            uint32_t delta = (uint32_t)ticks - (uint32_t)previous;
            /* Standard 2.4 i386 uptime wraps after 2^32 centiseconds. */
            next = delta > UINT32_MAX / 2u ? previous : previous + delta;
        }
        if (next >= initialized) return snag_errno(EOVERFLOW);
        if (atomic_compare_exchange_weak_explicit(&legacy_clock_ticks, &observed,
                initialized | next, memory_order_relaxed, memory_order_relaxed)) {
            if ((uint64_t)(time_t)(next / 100u) != next / 100u) return snag_errno(EOVERFLOW);
            out->tv_sec = (time_t)(next / 100u);
            out->tv_nsec = (long)(next % 100u) * 10000000L;
            return 0;
        }
    }
}

int
__wrap_clock_gettime(clockid_t clock, struct timespec *out)
{
    int rc = __real_clock_gettime(clock, out);
    /* musl translates an absent clock syscall into EINVAL for MONOTONIC.
     * The raw probe below still requires kernel ENOSYS before emulation. */
    if (rc == 0 || (errno != ENOSYS && !(clock == CLOCK_MONOTONIC && errno == EINVAL))) return rc;
    if (!out) return snag_errno(EFAULT);
    /* The old kernel ABI uses longs even when libc exposes 64-bit time_t. */
    struct {
        long seconds, fraction;
    } native;
    if (syscall(SYS_clock_gettime, clock, &native) == 0) {
        out->tv_sec = native.seconds;
        out->tv_nsec = native.fraction;
        return 0;
    }
    if (errno != ENOSYS) return -1;
    if (clock == CLOCK_REALTIME) {
        /* libc gettimeofday may call clock_gettime; do not recurse into it. */
        if (syscall(SYS_gettimeofday, &native, NULL) < 0) return -1;
        out->tv_sec = native.seconds;
        out->tv_nsec = native.fraction * 1000L;
        return 0;
    }
    return clock == CLOCK_MONOTONIC ? legacy_monotonic(out) : -1;
}
#endif

uint64_t
snag_time_ms(void)
{
#if defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 101200
    if (clock_gettime != NULL) {
        struct timespec ts;
        if (clock_gettime((clockid_t)0, &ts) < 0 || ts.tv_sec < 0) /* Darwin CLOCK_REALTIME */
            return 0;
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    }
    struct timeval tv;
    if (gettimeofday(&tv, NULL) < 0 || tv.tv_sec < 0) return 0;
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
#else
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) return 0;
    if ((uint64_t)ts.tv_sec > UINT64_MAX / 1000u) return UINT64_MAX;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

uint64_t
snag_monotonic_ms(void)
{
#if defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 101200
    if (clock_gettime != NULL) {
        struct timespec now;
        if (clock_gettime((clockid_t)6, &now) < 0 || now.tv_sec < 0) /* Darwin CLOCK_MONOTONIC */
            return 0;
        return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
    }
    return snag_session_clock_ms();
#else
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return 0u;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

/* Buffered writes already enter the kernel's asynchronous writeback cache.
 * No caller waits for storage barriers. Keep descriptor validation for existing
 * error paths; acknowledgement means written/visible, not power-loss durable. */
int
snag_sync_file(int fd)
{
    return fcntl(fd, F_GETFD) < 0 ? -1 : 0;
}

int
snag_sync_dir(int fd)
{
    return snag_sync_file(fd);
}

int
snag_fsync(int fd)
{
    return snag_sync_file(fd);
}
#endif

int
snag_write_full(int fd, const void *data, size_t len)
{
    const unsigned char *p = data;
    size_t done = 0;

    while (done < len) {
#ifdef _WIN32
        unsigned int take = len - done > INT_MAX ? INT_MAX : (unsigned int)(len - done);
        int n = _write(fd, p + done, take);
#else
        size_t take = len - done > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : len - done;
        ssize_t n = write(fd, p + done, take);
#endif
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) errno = EIO;
        return -1;
    }
    return 0;
}

/* Reject special files before opening; O_NONBLOCK also prevents FIFO races.
 * O_NOFOLLOW on every component prevents symlink traversal, including parents. */
static int
open_inspect_at(int parent, const char *name, bool security)
{
    snag_file_info before, after;
    int fd;

    if (snag_lstat_at(parent, name, &before) < 0) return -1;
    if (!S_ISREG(before.st_mode) && !S_ISDIR(before.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    fd = security ? snag_open_read_security_at(parent, name, false) :
                    snag_open_read_at(parent, name, false);
    if (fd < 0) return -1;
    if (snag_fstat(fd, &after) < 0 || before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino || (!S_ISREG(after.st_mode) && !S_ISDIR(after.st_mode))) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

int
snag_open_inspect_at(int parent, const char *name)
{
    return open_inspect_at(parent, name, false);
}

static int
open_inspect_path(const char *cwd, const char *path, bool security)
{
    char *copy, *part, *save = NULL;
    struct snag_buf full;
    int fd = -1;
    int *ancestors = NULL;
    size_t count = 0;
    bool absolute = snag_path_root_len(path) != 0u;

    snag_buf_init(&full, 8192u);
    if (snag_buf_printf(&full, "%s%s%s", absolute ? "" : cwd, absolute ? "" : "/", path) < 0 ||
        snag_buf_terminate(&full) < 0)
        goto out;
    copy = (char *)full.data;
    ancestors = malloc((full.len + 1u) * sizeof(*ancestors));
    if (!ancestors) goto out;
    snag_path_slashes(copy);
    size_t root = snag_path_root_len(copy);
    if (!root) {
        errno = EINVAL;
        goto out;
    }
    char first = copy[root];
    copy[root] = '\0';
    int root_fd = security ? snag_open_read_security_at(-1, copy, true) :
                             snag_open_read(copy, true);
    copy[root] = first;
    if (root_fd < 0) goto out;
    ancestors[count++] = root_fd;
    for (part = strtok_r(copy + root, "/", &save); part; part = strtok_r(NULL, "/", &save)) {
        if (!strcmp(part, ".") || !strcmp(part, "..")) {
            snag_file_info info;
            if (snag_fstat(ancestors[count - 1u], &info) < 0) goto out;
            if (!S_ISDIR(info.st_mode)) {
                errno = ENOTDIR;
                goto out;
            }
            if (part[1] == '.' && count > 1u) (void)close(ancestors[--count]);
        } else {
            int next = open_inspect_at(ancestors[count - 1u], part, security);
            if (next < 0) goto out;
            ancestors[count++] = next;
        }
    }
    fd = ancestors[--count];
out: {
    int saved = errno;
    while (count) (void)close(ancestors[--count]);
    free(ancestors);
    errno = saved;
}
    snag_buf_free(&full);
    return fd;
}

int
snag_open_inspect_path(const char *cwd, const char *path)
{
    return open_inspect_path(cwd, path, false);
}

int
snag_open_inspect_security_path(const char *cwd, const char *path)
{
    return open_inspect_path(cwd, path, true);
}
