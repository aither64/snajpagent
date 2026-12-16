/* SPDX-License-Identifier: GPL-2.0-only */
#include "base.h"
#include "base64.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
snag_parse_count(const char *text, uint64_t *count)
{
    uint64_t value = 0u;
    while (isspace((unsigned char)*text)) ++text;
    if (*text < '0' || *text > '9') return snag_errno(EINVAL);
    while (*text >= '0' && *text <= '9') {
        unsigned int digit = (unsigned int)(*text++ - '0');
        value = value > (UINT64_MAX - digit) / 10u ? UINT64_MAX : value * 10u + digit;
    }
    while (isspace((unsigned char)*text)) ++text;
    if (*text) return snag_errno(EINVAL);
    *count = value;
    return 0;
}

bool
snag_verbosity_command(const char *text, size_t len)
{
    return text && len >= 8u && memcmp(text, "/verbose", 8u) == 0 &&
           (len == 8u || text[8] == ' ' || text[8] == '\t' || text[8] == '\n');
}

static size_t
command_end(const char *text, size_t length, size_t start, const char **error)
{
    char quote = 0;
    for (size_t i = start; i < length; ++i) {
        char c = text[i];
        if (c == '\\' && quote != '\'') {
            if (++i == length) *error = "command chain ends with an escape";
        } else if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == ';') return i;
    }
    if (quote) *error = "command chain has an unclosed quote";
    return length;
}

bool
snag_command_chained(const char *text, size_t length)
{
    const char *error = NULL;
    return text && command_end(text, length, 0u, &error) < length;
}

const char *
snag_workspace_search(const char *text, size_t length)
{
    if (!text) return NULL;
    while (length && isspace((unsigned char)*text)) { ++text; --length; }
    if (length < 7u || memcmp(text, "/search", 7u) ||
        (length > 7u && !isspace((unsigned char)text[7])) ||
        snag_command_chained(text, length)) return NULL;
    text += 7u;
    length -= 7u;
    while (length && isspace((unsigned char)*text)) { ++text; --length; }
    return text;
}

size_t
snag_command_start(const char *text, size_t length)
{
    size_t start = 0u;
    while (start < length) {
        const char *error = NULL;
        size_t end = command_end(text, length, start, &error);
        if (end == length) break;
        start = end + 1u;
    }
    while (start < length && isspace((unsigned char)text[start])) ++start;
    return start;
}

static int
command_part(struct snag_command_line *line, const char *text, size_t start, size_t end,
    char prefix)
{
    while (start < end && isspace((unsigned char)text[start])) ++start;
    while (end > start && isspace((unsigned char)text[end - 1u])) --end;
    if (start == end) return 0;
    if (text[start] == prefix) ++start;
    if (start == end || text[start] == prefix || isspace((unsigned char)text[start])) {
        line->error = "command chain expects a command after each separator";
        return snag_errno(EINVAL);
    }
    if (prefix == '/' && snag_buf_putc(&line->parts, '/') < 0) return -1;
    bool argument = false;
    char quote = 0;
    for (size_t i = start; i < end; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (!argument && isspace(c)) {
            while (i + 1u < end && isspace((unsigned char)text[i + 1u])) ++i;
            c = ' ';
            argument = true;
        }
        if (c == '\\' && quote != '\'' && i + 1u < end) {
            if (text[i + 1u] == ';') {
                c = ';';
                ++i;
            } else {
                if (snag_buf_putc(&line->parts, c) < 0) return -1;
                c = (unsigned char)text[++i];
            }
        } else if (quote) {
            if (c == (unsigned char)quote) quote = 0;
        } else if (c == '\'' || c == '"') quote = (char)c;
        if (snag_buf_putc(&line->parts, c) < 0) return -1;
    }
    if (snag_buf_putc(&line->parts, 0u) < 0) return -1;
    ++line->count;
    return 0;
}

int
snag_command_line_parse(const char *text, size_t length, char prefix,
    struct snag_command_line *line)
{
    size_t start = 0u;
    memset(line, 0, sizeof(*line));
    snag_buf_init(&line->parts, SIZE_MAX);
    if (!text) return 0;
    while (start < length && isspace((unsigned char)text[start])) ++start;
    if (start == length || memchr(text, '\n', length) ||
        (prefix == '/' && (text[start] != '/' ||
            (start + 1u < length && text[start + 1u] == '/')))) return 0;
    bool separators = memchr(text, ';', length) != NULL;
    while (start < length) {
        const char *error = NULL;
        size_t end = command_end(text, length, start, &error);
        if (error && (line->chained || separators)) {
            line->error = error;
            return snag_errno(EINVAL);
        }
        if (end < length) line->chained = true;
        if (command_part(line, text, start, end, prefix) < 0) return -1;
        start = end < length ? end + 1u : length;
    }
    return 0;
}

bool
snag_verbosity_input(const char *text, size_t length)
{
    struct snag_command_line line;
    bool found = false;
    if (snag_command_line_parse(text, length, '/', &line) == 0) {
        size_t offset = 0u;
        for (size_t i = 0u; i < line.count; ++i) {
            const char *part = (const char *)line.parts.data + offset;
            size_t size = strlen(part);
            if (snag_verbosity_command(part, size)) found = true;
            offset += size + 1u;
        }
    }
    snag_buf_free(&line.parts);
    return found;
}

unsigned char
snag_irc_fold(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (unsigned char)(c + ('a' - 'A'));
    if (c == '[') return '{';
    if (c == ']') return '}';
    if (c == '\\') return '|';
    if (c == '^') return '~';
    return c;
}

bool
snag_irc_nick_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '[' ||
           c == ']' || c == '\\' || c == '`' || c == '_' || c == '^' || c == '{' || c == '}' ||
           c == '|' || c == '-';
}

bool
snag_irc_nick_mentioned(const char *text, const char *nick)
{
    size_t nick_len = strlen(nick);

    if (!nick_len) return false;
    for (size_t i = 0; text[i]; ++i) {
        size_t j;

        if (i != 0u && ((unsigned char)text[i - 1u] >= 0x80u ||
                           snag_irc_nick_char((unsigned char)text[i - 1u])))
            continue;
        for (j = 0u; j < nick_len && text[i + j]; ++j)
            if (snag_irc_fold((unsigned char)text[i + j]) != snag_irc_fold((unsigned char)nick[j]))
                break;
        if (j == nick_len && (unsigned char)text[i + nick_len] < 0x80u &&
            !snag_irc_nick_char((unsigned char)text[i + nick_len]))
            return true;
    }
    return false;
}

enum snag_irc_target_command
snag_irc_target_parse(const char *text, size_t len, uint32_t *id, size_t *body)
{
    size_t i = 1u;
    bool all;

    *id = 0u;
    *body = 0u;
    if (!text || len < 2u || text[0] != '/') return SNAG_IRC_TARGET_NONE;
    all = len >= 4u && memcmp(text, "/all", 4u) == 0 &&
          (len == 4u || text[4] == ' ' || text[4] == '\t' || text[4] == '\n');
    if (all) {
        i = 4u;
    } else {
        if (text[i] < '0' || text[i] > '9') return SNAG_IRC_TARGET_NONE;
        while (i < len && text[i] >= '0' && text[i] <= '9') {
            unsigned int digit = (unsigned int)(text[i++] - '0');
            if (*id > (UINT32_MAX - digit) / 10u) return SNAG_IRC_TARGET_INVALID;
            *id = *id * 10u + digit;
        }
        if (!*id || (i < len && text[i] != ' ' && text[i] != '\t' && text[i] != '\n'))
            return SNAG_IRC_TARGET_INVALID;
    }
    while (i < len && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n')) ++i;
    *body = i;
    if (all) return i < len ? SNAG_IRC_TARGET_ALL : SNAG_IRC_TARGET_INVALID;
    return i < len ? SNAG_IRC_TARGET_SEND : SNAG_IRC_TARGET_SELECT;
}

bool
snag_frontend_local_input(const char *text, size_t length)
{
    uint32_t destination;
    size_t body;
    return (snag_verbosity_input(text, length) && !snag_command_chained(text, length)) ||
        snag_irc_target_parse(text, length, &destination, &body) == SNAG_IRC_TARGET_SELECT;
}

char *
snag_path_join(const char *left, const char *right)
{
    size_t a = strlen(left), b = strlen(right);
    size_t need;
    char *path;

    if (!snag_size_add(a, b, &need) || !snag_size_add(need, 2u, &need) ||
        need > SNAG_PATH_MAX_BYTES + 1u) {
        errno = EOVERFLOW;
        return NULL;
    }
    path = malloc(need);
    if (path) {
        memcpy(path, left, a);
        bool root_slash = a && left[a - 1u] == '/' &&
            (a == 1u || snag_path_root_len(left) == a);
        if (!root_slash) path[a++] = '/';
        memcpy(path + a, right, b + 1u);
    }
    return path;
}

bool
snag_path_ascend(char *path)
{
    size_t root = snag_path_root_len(path), end = strlen(path);
    if (!root || end <= root) return false;
    while (end > root && path[end - 1u] == '/') --end;
    while (end > root && path[end - 1u] != '/') --end;
    while (end > root && path[end - 1u] == '/') --end;
    path[end] = '\0';
    return true;
}

int
snag_errorf(char *error, size_t size, const char *fmt, ...)
{
    va_list ap;

    if (!size) return -1;
    va_start(ap, fmt);
    (void)vsnprintf(error, size, fmt, ap);
    va_end(ap);
    return -1;
}

int
snag_fail(char *error, size_t size, int code, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    if (size) (void)vsnprintf(error, size, fmt, ap);
    va_end(ap);
    errno = code;
    return -1;
}

size_t
snag_utf8_size(unsigned char first)
{
    if (first < 0x80u) return 1u;
    if (first >= 0xc2u && first <= 0xdfu) return 2u;
    if (first >= 0xe0u && first <= 0xefu) return 3u;
    return first >= 0xf0u && first <= 0xf4u ? 4u : 0u;
}

int
snag_key_ref_compare(const void *left, const void *right)
{
    const struct snag_key_ref *a = left;
    const struct snag_key_ref *b = right;
    size_t n = a->len < b->len ? a->len : b->len;
    int cmp = memcmp(a->name, b->name, n);

    return cmp ? cmp : (a->len > b->len) - (a->len < b->len);
}

bool
snag_size_add(size_t a, size_t b, size_t *out)
{
    if (b > SIZE_MAX - a) return false;
    *out = a + b;
    return true;
}

void
snag_buf_init(struct snag_buf *buf, size_t max)
{
    memset(buf, 0, sizeof(*buf));
    buf->max = max;
}

int
snag_buf_read(struct snag_buf *buf, int fd)
{
    unsigned char bytes[8192];
    for (;;) {
        ssize_t got = read(fd, bytes, sizeof(bytes));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return got < 0 ? -1 : 0;
        if (snag_buf_append(buf, bytes, (size_t)got) < 0) return -2;
    }
}

void
snag_buf_reset(struct snag_buf *buf)
{
    buf->len = 0;
}

void
snag_buf_free(struct snag_buf *buf)
{
    free(buf->data);
    memset(buf, 0, sizeof(*buf));
}

int
snag_buf_reserve(struct snag_buf *buf, size_t extra)
{
    size_t need;
    size_t cap;
    unsigned char *next;

    if (!snag_size_add(buf->len, extra, &need) || need > buf->max) return snag_errno(EOVERFLOW);
    if (need <= buf->cap) return 0;
    cap = buf->cap ? buf->cap : 256u;
    while (cap < need) {
        if (cap > buf->max / 2u) {
            cap = buf->max;
            break;
        }
        cap *= 2u;
    }
    if (cap < need) return snag_errno(EOVERFLOW);
    next = realloc(buf->data, cap);
    if (!next) return -1;
    buf->data = next;
    buf->cap = cap;
    return 0;
}

int
snag_buf_append(struct snag_buf *buf, const void *data, size_t len)
{
    if ((len && !data) || snag_buf_reserve(buf, len) < 0) return -1;
    if (len) {
        if (!buf->data) return snag_errno(EFAULT);
        memcpy(buf->data + buf->len, data, len);
    }
    buf->len += len;
    return 0;
}

int
snag_buf_putc(struct snag_buf *buf, unsigned char c)
{
    return snag_buf_append(buf, &c, 1u);
}

int
snag_buf_vprintf(struct snag_buf *buf, const char *fmt, va_list ap)
{
    va_list copy;
    int n;

    va_copy(copy, ap);
    n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0 || (size_t)n > buf->max - buf->len) return snag_errno(EOVERFLOW);
    if (snag_buf_reserve(buf, (size_t)n + 1u) < 0) return -1;
    if (vsnprintf((char *)buf->data + buf->len, (size_t)n + 1u, fmt, ap) != n)
        return snag_errno(EIO);
    buf->len += (size_t)n;
    return 0;
}

int
snag_buf_printf(struct snag_buf *buf, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = snag_buf_vprintf(buf, fmt, ap);
    va_end(ap);
    return rc;
}

#ifdef SNAJPAGENT_LEGACY_PRINTF
static int
legacy_vfprintf(FILE *stream, const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (n < 0) return -1;
    char *text = malloc((size_t)n + 1u);
    if (!text) return -1;
    int result = vsnprintf(text, (size_t)n + 1u, format, args);
    if (result != n || fwrite(text, 1u, (size_t)n, stream) != (size_t)n) result = -1;
    free(text);
    return result;
}

int
snag_legacy_fprintf(FILE *stream, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = legacy_vfprintf(stream, format, args);
    va_end(args);
    return result;
}

int
snag_legacy_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = legacy_vfprintf(stdout, format, args);
    va_end(args);
    return result;
}
#endif

int
snag_buf_terminate(struct snag_buf *buf)
{
    if (snag_buf_reserve(buf, 1u) < 0) return -1;
    buf->data[buf->len] = '\0';
    return 0;
}

bool
snag_string_in(const char *value, const char *choices)
{
    size_t len = value ? strlen(value) : 0u;
    if (!len) return false;
    while (*choices) {
        size_t word = strcspn(choices, " ");
        if (word == len && !memcmp(value, choices, len)) return true;
        choices += word;
        if (*choices) ++choices;
    }
    return false;
}

bool
snag_text_blank(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
    return true;
}

/* Return the first scalar's byte length, or zero for invalid/incomplete UTF-8. */
size_t
snag_utf8_decode(const unsigned char *text, size_t len, uint32_t *out)
{
    size_t size = len ? snag_utf8_size(text[0]) : 0u;
    uint32_t cp;

    if (!size || size > len) return 0u;
    cp = text[0] & (size == 1u ? 0x7fu : size == 2u ? 0x1fu : size == 3u ? 0x0fu : 0x07u);
    for (size_t i = 1u; i < size; ++i) {
        if ((text[i] & 0xc0u) != 0x80u) return 0u;
        cp = (cp << 6) | (text[i] & 0x3fu);
    }
    if ((size == 2u && cp < 0x80u) || (size == 3u && cp < 0x800u) ||
        (size == 4u && cp < 0x10000u) || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu))
        return 0u;
    *out = cp;
    return size;
}

bool
snag_text_valid(const char *text, size_t min, size_t max)
{
    if (!text) return false;
    size_t len = 0u;
    if (max == SIZE_MAX)
        len = strlen(text);
    else
        while (len <= max && text[len]) ++len;
    return len >= min && len <= max && snag_utf8_valid((const unsigned char *)text, len, true);
}

bool
snag_utf8_valid(const unsigned char *s, size_t len, bool reject_nul)
{
    for (size_t i = 0u; i < len;) {
        uint32_t cp;
        size_t size = snag_utf8_decode(s + i, len - i, &cp);
        if (!size || (reject_nul && cp == 0u)) return false;
        i += size;
    }
    return true;
}

static void
hex_encode(const unsigned char *in, size_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2u] = hex[in[i] >> 4];
        out[i * 2u + 1u] = hex[in[i] & 15u];
    }
    out[len * 2u] = '\0';
}

int
snag_random_id(char out[SNAG_ID_HEX_LEN + 1u])
{
    unsigned char raw[16];

    if (snag_random_bytes(raw, sizeof(raw)) < 0) return -1;
    hex_encode(raw, sizeof(raw), out);
    return 0;
}

bool
snag_strcpy(char *dst, size_t size, const char *src)
{
    size_t len;

    if (!src || (len = strlen(src)) >= size) return false;
    memcpy(dst, src, len + 1u);
    return true;
}

char *
snag_strdup_checked(const char *s, size_t max)
{
    size_t len = strlen(s);
    char *copy;

    if (len > max) {
        errno = EOVERFLOW;
        return NULL;
    }
    copy = malloc(len + 1u);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1u);
    return copy;
}

char *
snag_join_words(char *const *words, size_t count, size_t max)
{
    struct snag_buf buf = {.max = max + 1u};
    for (size_t i = 0; i < count; ++i) {
        size_t len = strlen(words[i]);
        if (!snag_utf8_valid((const unsigned char *)words[i], len, true) ||
            (i && snag_buf_putc(&buf, ' ') < 0) || snag_buf_append(&buf, words[i], len) < 0) {
            snag_buf_free(&buf);
            errno = EINVAL;
            return NULL;
        }
    }
    if (snag_buf_terminate(&buf) < 0) {
        snag_buf_free(&buf);
        return NULL;
    }
    return (char *)buf.data;
}

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32u - (n))))

static const uint32_t sha256_k[64] = {0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu,
    0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu,
    0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u,
    0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u,
    0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static void
sha256_block(struct snag_sha256 *ctx, const unsigned char block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;

    for (size_t i = 0; i < 16; ++i)
        w[i] = ((uint32_t)block[i * 4u] << 24) | ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) | (uint32_t)block[i * 4u + 3u];
    for (size_t i = 16; i < 64; ++i) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = ctx->state[0];
    b = ctx->state[1];
    c = ctx->state[2];
    d = ctx->state[3];
    e = ctx->state[4];
    f = ctx->state[5];
    g = ctx->state[6];
    h = ctx->state[7];
    for (size_t i = 0; i < 64; ++i) {
        uint32_t s1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

void
snag_sha256_init(struct snag_sha256 *ctx)
{
    static const uint32_t init[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(ctx->state, init, sizeof(init));
    ctx->bit_count = 0;
    ctx->block_len = 0;
}

void
snag_sha256_update(struct snag_sha256 *ctx, const void *data, size_t len)
{
    const unsigned char *p = data;

    if (!len) return;
    ctx->bit_count += (uint64_t)len * 8u;
    if (ctx->block_len) {
        size_t take = 64u - ctx->block_len;
        if (take > len) take = len;
        memcpy(ctx->block + ctx->block_len, p, take);
        ctx->block_len += take;
        p += take;
        len -= take;
        if (ctx->block_len < 64u) return;
        sha256_block(ctx, ctx->block);
        ctx->block_len = 0u;
    }
    /* Hash complete borrowed blocks directly; retain only the partial tail. */
    while (len >= 64u) {
        sha256_block(ctx, p);
        p += 64u;
        len -= 64u;
    }
    if (len) {
        memcpy(ctx->block, p, len);
        ctx->block_len = len;
    }
}

void
snag_sha256_final(struct snag_sha256 *ctx, unsigned char out[32])
{
    uint64_t bits = ctx->bit_count;
    ctx->block[ctx->block_len++] = 0x80u;
    if (ctx->block_len > 56u) {
        memset(ctx->block + ctx->block_len, 0, 64u - ctx->block_len);
        sha256_block(ctx, ctx->block);
        ctx->block_len = 0;
    }
    memset(ctx->block + ctx->block_len, 0, 56u - ctx->block_len);
    for (size_t i = 0; i < 8u; ++i) ctx->block[63u - i] = (unsigned char)(bits >> (i * 8u));
    sha256_block(ctx, ctx->block);
    for (size_t i = 0; i < 8u; ++i) {
        out[i * 4u] = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4u + 1u] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4u + 2u] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4u + 3u] = (unsigned char)ctx->state[i];
    }
    memset(ctx, 0, sizeof(*ctx));
}

void
snag_sha256_hex(const void *data, size_t len, char out[SNAG_SHA256_HEX_LEN + 1u])
{
    struct snag_sha256 ctx;
    snag_sha256_init(&ctx);
    snag_sha256_update(&ctx, data, len);
    snag_sha256_final_hex(&ctx, out);
}

void
snag_sha256_final_hex(struct snag_sha256 *ctx, char out[SNAG_SHA256_HEX_LEN + 1u])
{
    unsigned char digest[32];
    snag_sha256_final(ctx, digest);
    hex_encode(digest, sizeof(digest), out);
}

bool
snag_hex_is_lower(const char *s, size_t len)
{
    for (size_t i = 0; i < len; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return s[len] == '\0';
}

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int
base64_buffer(void *opaque, const unsigned char *data, size_t len)
{
    return snag_buf_append(opaque, data, len);
}

int
snag_base64_append(struct snag_buf *out, const unsigned char *data, size_t len)
{
    struct snag_base64_stream stream = {0};
    return snag_base64_write(&stream, data, len, base64_buffer, out) < 0 ||
                   snag_base64_finish(&stream, base64_buffer, out) < 0
               ? -1
               : 0;
}

int
snag_base64_decode(struct snag_buf *out, const char *text)
{
    size_t len = strlen(text);
    if (len % 4u) return -1;
    for (size_t i = 0u; i < len; i += 4u) {
        unsigned int v = 0u, pad = 0u;
        for (size_t j = 0u; j < 4u; ++j) {
            const char *p = strchr(b64, text[i + j]);
            if (text[i + j] == '=') {
                if (j < 2u || i + 4u != len) return -1;
                ++pad;
                v <<= 6;
            } else {
                if (!p || pad) return -1;
                v = (v << 6) | (unsigned int)(p - b64);
            }
        }
        if ((pad == 1u && (v & 0xffu)) || (pad == 2u && (v & 0xffffu))) return -1;
        for (unsigned int j = 0u; j < 3u - pad; ++j)
            if (snag_buf_putc(out, (unsigned char)(v >> (16u - 8u * j))) < 0) return -1;
    }
    return 0;
}

/* Throughput in micro-tokens per second: fine enough that a slow stream still reads truthfully,
 * zero when nothing is measurable, and saturating rather than wrapping. */
uint64_t
snag_rate_microtokens_per_second(uint64_t tokens, uint64_t elapsed_ms)
{
    if (!tokens || !elapsed_ms) return 0u;
    if (tokens > UINT64_MAX / 1000000000u) return UINT64_MAX;
    return (tokens * 1000000000u) / elapsed_ms;
}

void
snag_format_count(char *out, size_t size, uint64_t value)
{
    static const char *const units[] = {"", "k", "M", "G", "T", "P"};
    uint64_t scaled = value, remainder = 0u;
    size_t unit = 0u;

    if (!out || size == 0u) return;
    out[0] = '\0';
    while (scaled >= 1000u && unit + 1u < sizeof(units) / sizeof(units[0])) {
        remainder = scaled % 1000u;
        scaled /= 1000u;
        ++unit;
    }
    if (unit == 0u) {
        (void)snprintf(out, size, "%llu", (unsigned long long)value);
        return;
    }
    /* Round to one decimal so a counter reads the way a person would say it. */
    uint64_t tenths = (remainder * 10u + 500u) / 1000u;
    if (tenths >= 10u) {
        ++scaled;
        tenths = 0u;
    }
    (void)snprintf(out, size, "%llu.%01llu%s", (unsigned long long)scaled,
        (unsigned long long)tenths, units[unit]);
}

uint64_t
snag_token_estimate(uint64_t bytes, struct snag_token_calibration calibration)
{
    if (!calibration.bytes || !calibration.tokens)
        return bytes / 4u + (bytes % 4u != 0u);
    /* Floating point avoids overflowing the product, including on 32-bit hosts.
     * Exact provider counts never pass through this local estimate. */
    long double value = (long double)bytes * calibration.tokens / calibration.bytes;
    if (value >= (long double)UINT64_MAX) return UINT64_MAX;
    uint64_t tokens = (uint64_t)value;
    return tokens + (tokens < value);
}

void
snag_token_calibration_add(struct snag_token_calibration *calibration,
    uint64_t bytes, uint64_t tokens)
{
    if (!bytes || !tokens || bytes > INT64_MAX / 2u || tokens > INT64_MAX / 2u) return;
    /* Byte weighting keeps tiny deltas from dominating a full prompt sample;
     * decay lets changing conversation content replace stale density. */
    calibration->bytes = calibration->bytes / 2u + bytes;
    calibration->tokens = calibration->tokens / 2u + tokens;
    if (calibration->samples < INT64_MAX) ++calibration->samples;
}

uint64_t
snag_token_bytes(uint64_t tokens, struct snag_token_calibration calibration)
{
    long double value = !calibration.bytes || !calibration.tokens
                            ? (long double)tokens * 4u
                            : (long double)tokens * calibration.bytes / calibration.tokens;
    if (value >= (long double)UINT64_MAX) return UINT64_MAX;
    /* Round budgets down, but allow a nonzero request to make progress. */
    return value < 1u && tokens ? 1u : (uint64_t)value;
}
