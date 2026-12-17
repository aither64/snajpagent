/* SPDX-License-Identifier: GPL-2.0-only */
#include "config.h"
#include "fs.h"
#include "base.h"
#include "snajpagent.h"
#include "rules.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

enum section {
    SECTION_NONE,
    SECTION_AGENT,
    SECTION_AUDIO,
    SECTION_TERMINAL,
    SECTION_TOP,
    SECTION_PROVIDER,
    SECTION_MODEL_LIMIT,
    SECTION_MODEL_ALIAS,
    SECTION_UI,
    SECTION_METRICS,
    SECTION_IRC,
    SECTION_TOOL,
    SECTION_RULE,
    SECTION_MCP,
    SECTION_SKILLS,
    SECTION_COUNT
};

struct parse_state {
    struct snag_config *config;
    enum section section;
    unsigned int seen_sections;
    const char *seen_keys[16];
    size_t provider_index;
    size_t model_limit_index;
    size_t model_alias_index;
    struct {
        char provider[SNAG_CONFIG_PROVIDER_NAME_MAX + 1u];
        struct snag_provider_model model;
    } *models;
    size_t model_count, model_capacity;
    json_t *rules;
    size_t rule_index;
    json_t *mcp_server;
};

static int
copy_value(char *dst, size_t size, const char *value)
{
    size_t len = strlen(value);
    if (!len || len >= size) return snag_errno(EINVAL);
    memcpy(dst, value, len + 1u);
    return 0;
}

static int
copy_header_value(char *dst, size_t size, const char *value)
{
    size_t len = strlen(value);
    if (!len || len >= size) goto invalid;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x20u || c > 0x7eu) goto invalid;
    }
    memcpy(dst, value, len + 1u);
    return 0;
invalid:
    return snag_errno(EINVAL);
}

void
snag_config_provider_init(struct snag_provider_config *provider, const char *name)
{
    memset(provider, 0, sizeof(*provider));
    (void)snprintf(provider->name, sizeof(provider->name), "%s", name);
    provider->connect_timeout_ms = 30000u;
    provider->idle_timeout_ms = 120000u;
    provider->request_timeout_ms = 1800000u;
    provider->auto_compact_input_tokens = SNAG_CONFIG_COMPACT_AUTO;
    provider->exact_token_count = SNAG_TOKEN_COUNT_AUTO;
    provider->native_compaction = true;
    provider->parallel_tool_calls = true;
    memcpy(provider->base_url, "https://api.openai.com", 23u);
}

void
snag_config_init(struct snag_config *config)
{
    static const char prompt[] =
        "{activity_spinner}{goal_spinner} {hour:02}:{minute:02}:{second:02} "
        "{chat:{operator}@{host} :}"
        "{rollout-idle:{provider}/{model}/{effort} {context:3}% {queued:({queue}) }›}"
        "{rollout-active:{provider}/{model}/{effort} {context:3}% {queued:({queue}) }»}";

    memset(config, 0, sizeof(*config));
    (void)snag_strcpy(
        config->terminal_download_dir, sizeof(config->terminal_download_dir), "~/Downloads");
    memcpy(config->model, "default", 8u);
    memcpy(config->reasoning_effort, "default", 8u);
    config->providers = calloc(8u, sizeof(*config->providers));
    config->model_limits = calloc(8u, sizeof(*config->model_limits));
    if (!config->providers || !config->model_limits) {
        free(config->providers);
        free(config->model_limits);
        config->providers = NULL;
        config->model_limits = NULL;
        return;
    }
    config->provider_capacity = 8u;
    config->model_limit_capacity = 8u;
    snag_config_provider_init(&config->providers[0], "openai");
    if (snag_secret_source_parse(
            &config->providers[0].api_key, "${OPENAI_API_KEY}", NULL, NULL, 0u) < 0)
        return;
    config->provider_count = 1u;
    config->max_goal_prompt_bytes = 4096u;
    config->max_turn_retries = 5u;
    config->max_turn_retries_overloaded = 0u;
    config->max_turn_retries_overlimit = 0u;
    config->retry_auto = true;
    config->read_agents_md = true;
#ifdef SNAJPAGENT_UPDATE_URL
    config->auto_update = strchr(SNAJPAGENT_VERSION, '-') == NULL;
    (void)snag_strcpy(config->update_url, sizeof(config->update_url), SNAJPAGENT_UPDATE_URL);
#endif
    config->color = SNAG_COLOR_AUTO;
    config->markdown = true;
    config->metrics_refresh_seconds = SNAG_CONFIG_METRICS_REFRESH_SECONDS;
    config->resume_history_turns = 1u;
    config->typing_pause_ms = 500u;
    memcpy(config->pager, "on", 3u);
    memcpy(config->prompt, prompt, sizeof(prompt));
    memcpy(config->prompt_spinner_goal, " ⚑", sizeof(" ⚑"));
    memcpy(config->prompt_spinner_provider, " ◴◷◶◵", sizeof(" ◴◷◶◵"));
    memcpy(config->prompt_spinner_tool, " ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏", sizeof(" ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏"));
    config->prompt_spinner_per_second = 8u;
    config->prompt_tool_spinner_off_delay_ms = 500u;
    memcpy(config->irc.listen, "localhost:6667", 15u);
    config->irc.history_lines = 200u;
    config->shell = snag_default_shell();
    config->default_yield_ms = 10000u;
    config->max_wait_ms = 60000u;
    config->max_parallel_commands = 4u;
    config->default_timeout_ms = 0u;
    config->max_timeout_ms = 86400000u;
    config->tool_output_bytes = SNAG_DEFAULT_TOOL_OUTPUT_BYTES;
    config->display_output_bytes = 0u;
    config->output_cache_bytes = 1024u * 1024u;
}

int
snag_config_add_secret(struct snag_config *config, const char *value, const char *source_path,
    char *error, size_t error_size)
{
    struct snag_secret_source *grown;

    if (!config || !value) return snag_errno(EINVAL);
    if (config->secret_count == config->secret_capacity) {
        size_t capacity = config->secret_capacity ? config->secret_capacity * 2u : 8u;
        if (capacity < config->secret_capacity) return snag_errno(EOVERFLOW);
        grown = realloc(config->secrets, capacity * sizeof(*grown));
        if (!grown) return snag_errno(ENOMEM);
        config->secrets = grown;
        config->secret_capacity = capacity;
    }
    memset(&config->secrets[config->secret_count], 0, sizeof(config->secrets[0]));
    if (snag_secret_source_parse(
            &config->secrets[config->secret_count], value, source_path, error, error_size) < 0) {
        snag_secret_source_free(&config->secrets[config->secret_count]);
        return -1;
    }
    ++config->secret_count;
    return 0;
}

void
snag_config_free(struct snag_config *config)
{
    snag_rules_free(config->rules);
    json_decref(config->skills_roots);
    json_decref(config->mcp_servers);
    for (size_t i = 0u; i < json_array_size(config->mcp_credentials); ++i) {
        json_t *value = json_array_get(config->mcp_credentials, i);
        snag_secret_clear((char *)json_string_value(value), json_string_length(value));
    }
    json_decref(config->mcp_credentials);
    free(config->shell);
    for (size_t i = 0; i < config->provider_count; ++i) {
        snag_secret_source_free(&config->providers[i].api_key);
        free(config->providers[i].models);
    }
    for (size_t i = 0; i < config->model_limit_count; ++i)
        json_decref(config->model_limits[i].reasoning_efforts);
    free(config->providers);
    free(config->model_limits);
    for (size_t i = 0; i < config->secret_count; ++i) snag_secret_source_free(&config->secrets[i]);
    free(config->secrets);
    memset(config, 0, sizeof(*config));
}

static char *
trim(char *s)
{
    char *end;
    while (*s == ' ' || *s == '\t' || *s == '\r') ++s;
    end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    *end = '\0';
    return s;
}

static int
parse_u64(const char *text, uint64_t min, uint64_t max, uint64_t *out)
{
    uint64_t value = 0u;

    if (!*text) goto invalid;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        uint64_t digit;

        if (*p < '0' || *p > '9') goto invalid;
        digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10u) goto invalid;
        value = value * 10u + digit;
    }
    if (value < min || value > max) goto invalid;
    *out = value;
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
parse_u32(const char *text, uint32_t min, uint32_t max, uint32_t *out)
{
    uint64_t value;
    if (parse_u64(text, min, max, &value) < 0) return -1;
    *out = (uint32_t)value;
    return 0;
}

static int
parse_bool(const char *text, bool *out)
{
    if (snag_string_in(text, "true 1")) {
        *out = true;
        return 0;
    }
    if (snag_string_in(text, "false 0")) {
        *out = false;
        return 0;
    }
    return snag_errno(EINVAL);
}

static int
parse_token_count(const char *text, enum snag_token_count_mode *out)
{
    bool enabled;

    if (strcmp(text, "auto") == 0)
        *out = SNAG_TOKEN_COUNT_AUTO;
    else if (parse_bool(text, &enabled) < 0)
        return -1;
    else
        *out = enabled ? SNAG_TOKEN_COUNT_STRICT : SNAG_TOKEN_COUNT_OFF;
    return 0;
}

static bool
unsafe_prompt_cp(uint32_t cp)
{
    return cp == 0x00ad || cp == 0x061c || cp == 0x200b || cp == 0x200e || cp == 0x200f ||
           (cp >= 0x202a && cp <= 0x202e) || cp == 0x2060 || (cp >= 0x2066 && cp <= 0x206f) ||
           cp == 0xfeff || (cp >= 0xfff9 && cp <= 0xfffb);
}

static int
parse_spinner(char dst[SNAG_CONFIG_SPINNER_MAX], const char *value)
{
    size_t len = strlen(value), pos, previous = SIZE_MAX;

    if (len < 3u || value[0] != '"' || value[len - 1u] != '"' ||
        len - 2u >= SNAG_CONFIG_SPINNER_MAX || memchr(value + 1u, '"', len - 2u))
        goto invalid;
    --len;
    pos = value[1] == '\\' && value[2] == '0' ? 3u : 1u;
    if (pos == 1u) {
        uint32_t cp;
        size_t n = snag_utf8_decode((const unsigned char *)value + 1u, len - 1u, &cp);

        if (!n || snag_char_width(cp) != 1 || unsafe_prompt_cp(cp)) goto invalid;
        pos += n;
    }
    while (pos < len) {
        uint32_t cp;
        size_t n = snag_utf8_decode((const unsigned char *)value + pos, len - pos, &cp);

        if (!n || snag_char_width(cp) != 1 || unsafe_prompt_cp(cp) ||
            (previous != SIZE_MAX && n == pos - previous &&
                memcmp(value + previous, value + pos, n) == 0))
            goto invalid;
        previous = pos;
        pos += n;
    }
    memcpy(dst, value + 1u, len - 1u);
    dst[len - 1u] = '\0';
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static size_t
prompt_end(const char *text, size_t len, size_t start)
{
    size_t depth = 1u;

    for (size_t i = start; i < len; ++i) {
        if (text[i] == '\\')
            ++i;
        else if (text[i] == '{')
            ++depth;
        else if (text[i] == '}' && !--depth)
            return i + 1u;
    }
    return 0u;
}

static int
prompt_body(const char *text, size_t len, const char *const values[SNAG_PROMPT_FIELD_COUNT],
    unsigned char marker, unsigned int spinners[3], unsigned int modes, unsigned int selected,
    unsigned int *seen, struct snag_buf *out)
{
    static const char *const fields[] = {"provider", "model", "effort", "operator", "host",
        "context", "mode", "queue", "model_nick", "session_name", "hour", "minute", "second",
        "goal_spinner", "activity_spinner"};
    static const char *const names[] = {"chat:", "rollout-idle:", "rollout-active:"};

    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        size_t field = 0u;

        if (c < 0x20u || c == 0x7fu) goto invalid;
        if (c == '\\') {
            if (++i >= len || (text[i] != '\\' && text[i] != '{' && text[i] != '}')) goto invalid;
            if (out && snag_buf_putc(out, (unsigned char)text[i]) < 0) return -1;
        } else if (c == '{') {
            size_t name = 3u;
            if (seen)
                for (name = 0u; name < 3u; ++name)
                    if (strncmp(text + i + 1u, names[name], strlen(names[name])) == 0) break;
            bool queued = len - i >= 8u && memcmp(text + i, "{queued:", 8u) == 0;
            if (name < 3u || queued) {
                size_t start = i + 1u + (queued ? 7u : strlen(names[name]));
                size_t end = prompt_end(text, len, start);
                bool display = out && (queued ? strcmp(values[SNAG_PROMPT_QUEUE], "0") != 0
                                              : name == selected);
                if (!end || end == start + 1u || (name < 3u && (*seen & (1u << name))) ||
                    prompt_body(text + start, end - start - 1u, values, marker, spinners,
                        queued ? modes : 1u << name, selected, NULL, display ? out : NULL) < 0)
                    goto invalid;
                if (name < 3u) *seen |= 1u << name;
                i = end - 1u;
                continue;
            }
            const char *end = memchr(text + i + 1u, '}', len - i - 1u);
            size_t field_len = end ? (size_t)(end - text - i - 1u) : 0u;
            const char *format = memchr(text + i + 1u, ':', field_len);
            size_t width = 0u;
            unsigned char fill = ' ';

            if (format) field_len = (size_t)(format - text - i - 1u);

            while (field < sizeof(fields) / sizeof(fields[0]) &&
                   (strlen(fields[field]) != field_len ||
                       memcmp(fields[field], text + i + 1u, field_len) != 0))
                ++field;
            if (!end || field == sizeof(fields) / sizeof(fields[0])) goto invalid;
            if (format) {
                bool clock = field >= SNAG_PROMPT_HOUR && field <= SNAG_PROMPT_SECOND;

                if (field != SNAG_PROMPT_CONTEXT && field != SNAG_PROMPT_QUEUE && !clock)
                    goto invalid;
                ++format;
                if (format < end && *format == '0') {
                    if (!clock) goto invalid;
                    fill = '0';
                    ++format;
                }
                if (format == end || *format < '1' || *format > '9') goto invalid;
                for (; format < end; ++format) {
                    if (*format < '0' || *format > '9' ||
                        width > (SNAG_TERM_LABEL_BYTES - 2u - (unsigned int)(*format - '0')) / 10u)
                        goto invalid;
                    width = width * 10u + (unsigned int)(*format - '0');
                }
            }
            if (field >= SNAG_PROMPT_FIELD_COUNT) {
                unsigned int bit = 1u << (field - SNAG_PROMPT_FIELD_COUNT);
                for (unsigned int mode = 0u; mode < 3u; ++mode) {
                    if (!(modes & (1u << mode))) continue;
                    if (spinners[mode] & bit) goto invalid;
                    spinners[mode] |= bit;
                }
                if (out && snag_buf_putc(out, marker + field - SNAG_PROMPT_FIELD_COUNT) < 0)
                    goto invalid;
            } else if (out) {
                size_t value_len = strlen(values[field]);

                if (values[field][0] == '-') fill = ' ';
                for (size_t pad = value_len; pad < width; ++pad)
                    if (snag_buf_putc(out, fill) < 0) goto invalid;
                if (snag_buf_append(out, values[field], value_len) < 0) goto invalid;
            }
            i = (size_t)(end - text);
        } else if (c == '}') {
            goto invalid;
        } else if (out && snag_buf_putc(out, c) < 0) {
            return -1;
        }
    }
    if (!seen || *seen == 7u) return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
parse_prompt(const char *text, unsigned int selected,
    const char *const values[SNAG_PROMPT_FIELD_COUNT], unsigned char marker, struct snag_buf *out)
{
    unsigned int seen = 0u, spinners[3] = {0u};
    return prompt_body(text, strlen(text), values, marker, spinners, 7u, selected, &seen, out);
}

int
snag_config_prompt_expand(const char *text, unsigned int mode,
    const char *const values[SNAG_PROMPT_FIELD_COUNT], unsigned char marker, char *label,
    size_t label_size)
{
    if (!text || mode >= 3u || !values || !label || label_size < 2u || marker > 0xfeu)
        return snag_errno(EINVAL);
    /* Reserve cannot grow past this caller-owned buffer. */
    struct snag_buf out = {
        .data = (unsigned char *)label, .cap = label_size, .max = label_size};
    if (parse_prompt(text, mode, values, marker, &out) < 0 || !out.len ||
        snag_buf_putc(&out, ' ') < 0 || snag_buf_terminate(&out) < 0)
        return -1;
    return 0;
}

static int
copy_base_url(char *dst, size_t size, const char *value)
{
    const char *host;
    const char *path;
    size_t len = strlen(value);
    size_t scheme_len;

    if (strncmp(value, "https://", 8u) == 0)
        scheme_len = 8u;
    else if (strncmp(value, "http://", 7u) == 0)
        scheme_len = 7u;
    else
        goto invalid;
    while (len > scheme_len && value[len - 1u] == '/') --len;
    if (len >= size) goto invalid;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x21u || c > 0x7eu || c == '?' || c == '#') goto invalid;
    }
    host = value + scheme_len;
    if (host >= value + len || *host == '/') goto invalid;
    path = memchr(host, '/', (size_t)(value + len - host));
    if (path == host) goto invalid;
    memcpy(dst, value, len);
    dst[len] = '\0';
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
grow_providers(struct snag_config *config)
{
    struct snag_provider_config *grown;
    size_t capacity;

    if (config->provider_count < config->provider_capacity) return 0;
    capacity = config->provider_capacity ? config->provider_capacity * 2u : 8u;
    if (capacity < config->provider_capacity) return snag_errno(EOVERFLOW);
    grown = realloc(config->providers, capacity * sizeof(*grown));
    if (!grown) return -1;
    config->providers = grown;
    config->provider_capacity = capacity;
    return 0;
}

static int
grow_model_limits(struct snag_config *config)
{
    struct snag_model_limit_config *grown;
    size_t capacity;

    if (config->model_limit_count < config->model_limit_capacity) return 0;
    capacity = config->model_limit_capacity ? config->model_limit_capacity * 2u : 8u;
    if (capacity < config->model_limit_capacity) return snag_errno(EOVERFLOW);
    grown = realloc(config->model_limits, capacity * sizeof(*grown));
    if (!grown) return -1;
    config->model_limits = grown;
    config->model_limit_capacity = capacity;
    return 0;
}

static int
set_provider_section(struct parse_state *state, const char *name)
{
    struct snag_config *config = state->config;

    if (!snag_config_name_valid(name)) goto invalid;
    for (size_t i = 0; i < config->provider_count; ++i)
        if (strcmp(config->providers[i].name, name) == 0) goto invalid;
    if (grow_providers(config) < 0) return -1;
    state->provider_index = config->provider_count++;
    snag_config_provider_init(&config->providers[state->provider_index], name);
    state->section = SECTION_PROVIDER;
    return 0;
invalid:
    return snag_errno(EINVAL);
}

bool
snag_config_name_valid(const char *name)
{
    const unsigned char *p = (const unsigned char *)name;

    if (!name || !*p || strlen(name) > SNAG_CONFIG_PROVIDER_NAME_MAX) return false;
    for (; *p; ++p)
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                *p == '.' || *p == '_' || *p == '-'))
            return false;
    return true;
}

static int
set_model_limit_section(struct parse_state *state, char *name)
{
    struct snag_config *config = state->config;
    struct snag_model_limit_config *limit;
    char *slash = strchr(name, '/');
    const char *model = slash ? slash + 1u : "";

    if ((slash && (slash == name || !slash[1])) ||
        !snag_text_valid(model, 0u, SNAG_CONFIG_MODEL_MAX - 1u))
        goto invalid;
    if (slash) *slash = '\0';
    if (!snag_config_name_valid(name)) goto invalid;
    for (size_t i = 0; i < config->model_limit_count; ++i)
        if (strcmp(config->model_limits[i].provider, name) == 0 &&
            strcmp(config->model_limits[i].model, model) == 0)
            goto invalid;
    if (grow_model_limits(config) < 0) return -1;
    state->model_limit_index = config->model_limit_count++;
    limit = &config->model_limits[state->model_limit_index];
    memset(limit, 0, sizeof(*limit));
    (void)snprintf(limit->provider, sizeof(limit->provider), "%s", name);
    (void)snprintf(limit->model, sizeof(limit->model), "%s", model);
    state->section = SECTION_MODEL_LIMIT;
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
set_model_alias_section(struct parse_state *state, char *name)
{
    char *slash = strchr(name, '/');
    size_t index;

    if (!slash) goto invalid;
    *slash = '\0';
    if (!snag_config_name_valid(name) || !snag_config_name_valid(slash + 1u)) goto invalid;
    for (size_t i = 0; i < state->model_count; ++i)
        if (strcmp(state->models[i].provider, name) == 0 &&
            strcmp(state->models[i].model.name, slash + 1u) == 0)
            goto invalid;
    if (state->model_count == state->model_capacity) {
        size_t capacity = state->model_capacity ? state->model_capacity * 2u : 8u;
        void *grown;
        if (capacity < state->model_capacity) goto invalid;
        grown = realloc(state->models, capacity * sizeof(*state->models));
        if (!grown) return -1;
        state->models = grown;
        state->model_capacity = capacity;
    }
    index = state->model_alias_index = state->model_count++;
    memset(&state->models[index], 0, sizeof(state->models[index]));
    (void)snag_strcpy(state->models[index].provider, sizeof(state->models[index].provider), name);
    (void)snag_strcpy(
        state->models[index].model.name, sizeof(state->models[index].model.name), slash + 1u);
    state->section = SECTION_MODEL_ALIAS;
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
set_rule_section(struct parse_state *state, const char *name)
{
    json_t *rule;

    if (!snag_config_name_valid(name)) goto invalid;
    for (size_t i = 0u; state->rules && i < json_array_size(state->rules); ++i) {
        const char *other = snag_json_string(json_array_get(state->rules, i), "name");
        if (other && strcmp(other, name) == 0) goto invalid;
    }
    if (!state->rules) {
        state->rules = json_array();
        if (!state->rules) return -1;
    }
    rule = json_object();
    if (!rule) return -1;
    if (json_object_set_new(rule, "name", json_string(name)) < 0 ||
        json_array_append_new(state->rules, rule) < 0)
        return -1;
    state->rule_index = json_array_size(state->rules) - 1u;
    state->section = SECTION_RULE;
    return 0;
invalid:
    return snag_errno(EINVAL);
}

static int
set_mcp_section(struct parse_state *state, const char *name)
{
    if (!snag_config_name_valid(name)) return snag_errno(EINVAL);
    if (!state->config->mcp_servers) state->config->mcp_servers = json_object();
    if (!state->config->mcp_servers) return -1;
    if (json_object_get(state->config->mcp_servers, name)) return snag_errno(EINVAL);
    json_t *server = json_object();
    if (!server || json_object_set_new(state->config->mcp_servers, name, server) < 0) return -1;
    state->mcp_server = server;
    state->section = SECTION_MCP;
    return 0;
}

static int
set_section(struct parse_state *state, char *name)
{
    enum section section;
    if (strcmp(name, "agent") == 0)
        section = SECTION_AGENT;
    else if (strcmp(name, "terminal") == 0)
        section = SECTION_TERMINAL;
    else if (strcmp(name, "top") == 0)
        section = SECTION_TOP;
    else if (strncmp(name, "mcp ", 4u) == 0)
        return set_mcp_section(state, trim(name + 4u));
    else if (strncmp(name, "provider ", 9u) == 0)
        return set_provider_section(state, trim(name + 9u));
    else if (strncmp(name, "model-limit ", 12u) == 0)
        return set_model_limit_section(state, trim(name + 12u));
    else if (strncmp(name, "model-alias ", 12u) == 0)
        return set_model_alias_section(state, trim(name + 12u));
    else if (strncmp(name, "rule ", 5u) == 0)
        return set_rule_section(state, trim(name + 5u));
    else if (strcmp(name, "audio") == 0)
        section = SECTION_AUDIO;
    else if (strcmp(name, "ui") == 0)
        section = SECTION_UI;
    else if (strcmp(name, "metrics") == 0)
        section = SECTION_METRICS;
    else if (strcmp(name, "irc") == 0)
        section = SECTION_IRC;
    else if (strcmp(name, "skills") == 0)
        section = SECTION_SKILLS;
    else if (strcmp(name, "tool") == 0)
        section = SECTION_TOOL;
    else {
        return snag_errno(EINVAL);
    }
    if (state->seen_sections & (1u << section)) return snag_errno(EINVAL);
    state->seen_sections |= 1u << section;
    state->section = section;
    return 0;
}

static int
claim_key(struct parse_state *state, const char *key)
{
    /* Keys live through parse_file: borrowed text or canonical alias literals. */
    if ((state->section == SECTION_IRC && strcmp(key, "client") == 0) ||
        (state->section == SECTION_TOOL && strcmp(key, "secret") == 0))
        return 0;
    for (size_t i = 0; i < sizeof(state->seen_keys) / sizeof(state->seen_keys[0]); ++i) {
        if (!state->seen_keys[i]) {
            state->seen_keys[i] = key;
            return 0;
        }
        if (strcmp(state->seen_keys[i], key) == 0) break;
    }
    return snag_errno(EINVAL);
}

enum setting_kind {
    SET_TEXT,
    SET_HEADER,
    SET_HTTPS,
    SET_U32,
    SET_U64,
    SET_BOOL,
    SET_SPINNER,
    SET_EFFORTS
};

bool
snag_config_efforts_valid(const json_t *efforts)
{
    if (!json_is_array(efforts)) return false;
    for (size_t i = 0; i < json_array_size(efforts); ++i) {
        const char *effort =
            snag_json_bounded_string(json_array_get(efforts, i), SNAG_CONFIG_EFFORT_MAX - 1u);
        if (!effort) return false;
        for (const unsigned char *p = (const unsigned char *)effort; *p; ++p)
            if (*p <= 0x20u || *p == 0x7fu || *p == '/') return false;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(json_string_value(json_array_get(efforts, j)), effort)) return false;
    }
    return true;
}

static int
parse_audio(struct parse_state *state, const char *key, const char *value)
{
    struct snag_audio_config *audio = &state->config->audio;
    if (!strcmp(key, "provider"))
        return copy_header_value(audio->provider, sizeof(audio->provider), value);
    if (!strcmp(key, "listen_model"))
        return copy_header_value(audio->listen_model, sizeof(audio->listen_model), value);
    if (!strcmp(key, "transcribe_model"))
        return copy_header_value(audio->transcribe_model, sizeof(audio->transcribe_model), value);
    if (!strcmp(key, "speech_model"))
        return copy_header_value(audio->speech_model, sizeof(audio->speech_model), value);
    if (!strcmp(key, "realtime_model"))
        return copy_header_value(audio->realtime_model, sizeof(audio->realtime_model), value);
    if (!strcmp(key, "conversation_model")) {
        return copy_header_value(
            audio->conversation_model, sizeof(audio->conversation_model), value);
    }
    if (!strcmp(key, "voice_assets"))
        return copy_value(audio->voice_assets, sizeof(audio->voice_assets), value);
    if (!strcmp(key, "provider_transcription"))
        return parse_bool(value, &audio->provider_transcription);
    if (!strcmp(key, "transcription_provider"))
        return copy_header_value(
            audio->transcription_provider, sizeof(audio->transcription_provider), value);
    if (!strcmp(key, "voice")) return copy_header_value(audio->voice, sizeof(audio->voice), value);
    if (!strcmp(key, "capture_device"))
        return copy_value(audio->capture_device, sizeof(audio->capture_device), value);
    if (!strcmp(key, "playback_device"))
        return copy_value(audio->playback_device, sizeof(audio->playback_device), value);
    errno = EINVAL;
    return -1;
}

const struct snag_model_limit_config *
snag_config_model_limit_exact(
    const struct snag_config *config, const char *provider, const char *model)
{
    if (!config || !provider || !model) return NULL;
    for (size_t i = 0; i < config->model_limit_count; ++i)
        if (strcmp(config->model_limits[i].provider, provider) == 0 &&
            strcmp(config->model_limits[i].model, model) == 0)
            return &config->model_limits[i];
    return NULL;
}

static int
parse_clipboard(const char *value, enum snag_clipboard_policy *policy)
{
    static const char *const names[] = {"native", "osc52", "off"};
    char name[16];
    if (copy_value(name, sizeof(name), value) < 0) return -1;
    for (size_t i = 0u; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!strcmp(name, names[i])) {
            *policy = (enum snag_clipboard_policy)i;
            return 0;
        }
    }
    return snag_errno(EINVAL);
}

static int
parse_mcp(struct parse_state *state, const char *key, const char *value)
{
    json_t *parsed = NULL;
    if (claim_key(state, key) < 0) return -1;
    if (snag_string_in(key, "enabled public_client")) {
        bool flag;
        if (parse_bool(value, &flag) < 0) return -1;
        parsed = json_boolean(flag);
    } else if (!strcmp(key, "timeout_ms")) {
        uint32_t timeout;
        if (parse_u32(value, 1u, INT_MAX, &timeout) < 0) return -1;
        parsed = json_integer(timeout);
    } else if (!strcmp(key, "protocol_version")) {
        if (!snag_string_in(value, SNAG_MCP_VERSIONS)) return snag_errno(EINVAL);
        parsed = json_string(value);
    } else if (snag_string_in(key, "allow_tools deny_tools read_only_tools")) {
        parsed = snag_json_load_strict((const unsigned char *)value, strlen(value),
            SNAG_CONFIG_FILE_MAX, NULL, 0u);
        if (!json_is_array(parsed)) goto invalid;
        for (size_t i = 0u; i < json_array_size(parsed); ++i) {
            const char *name = json_string_value(json_array_get(parsed, i));
            if (!name || !*name) goto invalid;
        }
    } else if (snag_string_in(key,
        "url resource issuer client_id client_secret scope identity redirect_uri")) {
        if (!*value) return snag_errno(EINVAL);
        if (!strcmp(key, "client_secret")) {
            struct snag_secret_source source = {0};
            int rc = snag_secret_source_parse(&source, value, state->config->source_path, NULL, 0u);
            snag_secret_source_free(&source);
            if (rc < 0) return -1;
        }
        parsed = json_string(value);
    } else {
        return snag_errno(EINVAL);
    }
    if (!parsed || json_object_set_new(state->mcp_server, key, parsed) < 0) return -1;
    if (json_is_true(json_object_get(state->mcp_server, "public_client")) &&
        json_object_get(state->mcp_server, "client_secret")) return snag_errno(EINVAL);
    return 0;
invalid:
    json_decref(parsed);
    return snag_errno(EINVAL);
}

static const char *const top_keys[] = {
    "delay_ms", "sort", "visible", "color", "extra_width", "reverse", "highlight",
    "commands", "fields"};

static int
top_setting(struct snag_top_settings *settings, const char *key, const char *value)
{
    struct snag_top_settings ignored = {0};
    if (!settings) settings = &ignored;
    size_t k = 0u;
    while (k < sizeof(top_keys) / sizeof(top_keys[0]) && strcmp(key, top_keys[k])) ++k;
    if (k == sizeof(top_keys) / sizeof(top_keys[0])) return -1;
    if (k == 8u) {
        size_t count = strlen(value), at = 0u;
        bool legacy = count == SNAG_TOP_FIELDS + 1u;
        if (count != SNAG_TOP_FIELDS && !legacy) return -1;
        unsigned int seen = 0u;
        for (size_t i = 0u; i < count; ++i) {
            unsigned int f = (unsigned int)(value[i] - '0');
            if (f >= count || (seen & (1u << f))) return -1;
            seen |= 1u << f;
            if (legacy && f == 7u) continue;
            settings->fields[at++] = (char)('0' + (legacy && f == 8u ? 7u : f));
        }
        settings->fields[at] = '\0';
        return (int)k;
    }
    if (k >= 5u) {
        bool flag;
        if (!strcmp(value, "true")) flag = true;
        else if (!strcmp(value, "false")) flag = false;
        else return -1;
        if (k == 5u) settings->reverse = flag;
        else if (k == 6u) settings->highlight = flag;
        else settings->commands = flag;
        return (int)k;
    }
    char *end;
    errno = 0;
    long n = strtol(value, &end, 10);
    if (!*value || *end || errno) return -1;
    if (k == 0u && n >= 200 && n <= 86400000) settings->delay_ms = (unsigned int)n;
    else if (k == 1u && n >= 0 && n <= (long)SNAG_TOP_FIELDS) settings->sort = (unsigned int)n;
    else if (k == 2u && n > 0 && n < (1 << (SNAG_TOP_FIELDS + 1u)))
        settings->visible = (unsigned int)n;
    else if (k == 3u && n >= 0 && n <= 2) settings->color = (unsigned int)n;
    else if (k == 4u && n >= -1 && n <= INT_MAX) settings->extra_width = (int)n;
    else return -1;
    return (int)k;
}

static int
parse_setting(struct parse_state *state, const char *key, const char *value)
{
    if (state->section == SECTION_MCP) return parse_mcp(state, key, value);
    if (state->section == SECTION_AUDIO) return parse_audio(state, key, value);
    if ((state->section == SECTION_TOOL && !strcmp(key, "max_output_tokens")) ||
        ((state->section == SECTION_TOOL || state->section == SECTION_MODEL_LIMIT) &&
            !strcmp(key, "tool_output_approx_tokens"))) {
        uint32_t tokens;
        if (claim_key(state, "tool_output_bytes") < 0 ||
            parse_u32(value, 1u, SNAG_CONFIG_TOKEN_LIMIT_MAX, &tokens) < 0)
            goto invalid;
        uint64_t bytes = snag_token_bytes(tokens, (struct snag_token_calibration){0});
        uint32_t applied = bytes > SNAG_CONFIG_TOKEN_LIMIT_MAX ? SNAG_CONFIG_TOKEN_LIMIT_MAX
                                                              : (uint32_t)bytes;
        if (state->section == SECTION_TOOL) {
            state->config->tool_output_approx_tokens = tokens;
            state->config->tool_output_bytes = applied;
        } else {
            struct snag_model_limit_config *limit =
                &state->config->model_limits[state->model_limit_index];
            limit->tool_output_approx_tokens = tokens;
            limit->tool_output_bytes = applied;
            limit->execution_present |= SNAG_MODEL_EXEC_TOOL_OUTPUT;
        }
        return 0;
    }
    if (state->section == SECTION_TOOL && !strcmp(key, "max_output_bytes"))
        key = "display_output_bytes";
    struct snag_config *config = state->config;
    struct snag_provider_config *provider = &config->providers[state->provider_index];
    struct snag_model_limit_config *limit = &config->model_limits[state->model_limit_index];
    struct snag_irc_config *irc = &config->irc;
    if (state->section == SECTION_TERMINAL && !strcmp(key, "clipboard")) {
        if (claim_key(state, key) < 0 || parse_clipboard(value, &config->terminal_clipboard) < 0)
            goto invalid;
        return 0;
    }
    if (state->section == SECTION_MODEL_LIMIT) {
        const struct {
            const char *key;
            uint32_t *target, min, max, present;
        } execution[] = {{"default_yield_ms", &limit->default_yield_ms, 0u, UINT32_MAX,
                             SNAG_MODEL_EXEC_DEFAULT_YIELD},
            {"max_wait_ms", &limit->max_wait_ms, 1u, UINT32_MAX, SNAG_MODEL_EXEC_MAX_WAIT},
            {"max_parallel_commands", &limit->max_parallel_commands, 1u, UINT32_MAX,
                SNAG_MODEL_EXEC_MAX_PARALLEL},
            {"default_timeout_ms", &limit->default_timeout_ms, 0u, UINT32_MAX,
                SNAG_MODEL_EXEC_DEFAULT_TIMEOUT},
            {"max_timeout_ms", &limit->max_timeout_ms, 1u, UINT32_MAX, SNAG_MODEL_EXEC_MAX_TIMEOUT},
            {"tool_output_bytes", &limit->tool_output_bytes, 1u, SNAG_CONFIG_TOKEN_LIMIT_MAX,
                SNAG_MODEL_EXEC_TOOL_OUTPUT},
            {"output_cache_bytes", &limit->output_cache_bytes, 0u, SNAG_CONFIG_OUTPUT_CACHE_MAX,
                SNAG_MODEL_EXEC_OUTPUT_CACHE}};
        for (size_t i = 0u; i < sizeof(execution) / sizeof(execution[0]); ++i) {
            if (strcmp(key, execution[i].key) != 0) continue;
            if (claim_key(state, key) < 0 ||
                parse_u32(value, execution[i].min, execution[i].max, execution[i].target) < 0)
                goto invalid;
            limit->execution_present |= execution[i].present;
            return 0;
        }
    }
    const struct {
        enum section section;
        const char *key;
        enum setting_kind kind;
        void *target;
        uint64_t min, max;
    } settings[] = {{SECTION_TERMINAL, "download_dir", SET_TEXT, config->terminal_download_dir, 0,
                        sizeof(config->terminal_download_dir)},
        {SECTION_AGENT, "auto_update", SET_BOOL, &config->auto_update, 0, 0},
        {SECTION_AGENT, "update_url", SET_HTTPS, config->update_url, 0, sizeof(config->update_url)},
        {SECTION_AGENT, "provider", SET_TEXT, config->provider, 0, sizeof(config->provider)},
        {SECTION_AGENT, "model", SET_TEXT, config->model, 0, sizeof(config->model)},
        {SECTION_AGENT, "reasoning_effort", SET_TEXT, config->reasoning_effort, 0,
            sizeof(config->reasoning_effort)},
        {SECTION_AGENT, "max_goal_prompt_bytes", SET_U32, &config->max_goal_prompt_bytes, 1,
            1024u * 1024u},
        {SECTION_AGENT, "read_agents_md", SET_BOOL, &config->read_agents_md, 0, 0},
        {SECTION_AGENT, "allow_model_change", SET_BOOL, &config->allow_model_change, 0, 0},
        {SECTION_AGENT, "max_turn_retries", SET_U32, &config->max_turn_retries, 0, UINT32_MAX},
        {SECTION_AGENT, "max_turn_retries_overloaded", SET_U32,
            &config->max_turn_retries_overloaded, 0, UINT32_MAX},
        {SECTION_AGENT, "max_turn_retries_overlimit", SET_U32,
            &config->max_turn_retries_overlimit, 0, UINT32_MAX},
        {SECTION_AGENT, "retry_auto", SET_BOOL, &config->retry_auto, 0, 0},
        {SECTION_AGENT, "fallback_model", SET_TEXT, config->fallback_model, 0,
            sizeof(config->fallback_model)},
        {SECTION_PROVIDER, "parallel_tool_calls", SET_BOOL, &provider->parallel_tool_calls, 0, 0},
        {SECTION_PROVIDER, "connect_timeout_ms", SET_U32, &provider->connect_timeout_ms, 1000,
            120000},
        {SECTION_PROVIDER, "idle_timeout_ms", SET_U32, &provider->idle_timeout_ms, 1000, 600000},
        {SECTION_PROVIDER, "request_timeout_ms", SET_U32, &provider->request_timeout_ms, 1000,
            3600000},
        {SECTION_PROVIDER, "native_compaction", SET_BOOL, &provider->native_compaction, 0, 0},
        {SECTION_PROVIDER, "fallback_daybreak", SET_BOOL, &provider->fallback_daybreak, 0, 0},
        {SECTION_PROVIDER, "primary_daybreak", SET_BOOL, &provider->primary_daybreak, 0, 0},
        {SECTION_PROVIDER, "leading_instructions", SET_BOOL, &provider->leading_instructions, 0, 0},
        {SECTION_PROVIDER, "openrouter_referer", SET_HEADER, provider->openrouter_referer, 0,
            sizeof(provider->openrouter_referer)},
        {SECTION_PROVIDER, "openrouter_title", SET_HEADER, provider->openrouter_title, 0,
            sizeof(provider->openrouter_title)},
        {SECTION_MODEL_LIMIT, "context_window_tokens", SET_U64, &limit->context_window_tokens, 1,
            SNAG_CONFIG_TOKEN_LIMIT_MAX},
        {SECTION_MODEL_LIMIT, "max_input_tokens", SET_U64, &limit->max_input_tokens, 1,
            SNAG_CONFIG_TOKEN_LIMIT_MAX},
        {SECTION_MODEL_LIMIT, "max_output_tokens", SET_U64, &limit->max_output_tokens, 1,
            SNAG_CONFIG_TOKEN_LIMIT_MAX},
        {SECTION_MODEL_LIMIT, "image_tokens", SET_U64, &limit->image_tokens, 1,
            SNAG_CONFIG_TOKEN_LIMIT_MAX},
        {SECTION_MODEL_LIMIT, "reasoning_efforts", SET_EFFORTS, &limit->reasoning_efforts, 0, 0},
        {SECTION_MODEL_LIMIT, "steering", SET_TEXT, limit->steering, 0, sizeof(limit->steering)},
        {SECTION_MODEL_ALIAS, "model", SET_HEADER,
            state->models[state->model_alias_index].model.upstream, 0, SNAG_CONFIG_MODEL_MAX},
        {SECTION_UI, "typing_pause_ms", SET_U32, &config->typing_pause_ms, 0, 5000},
        {SECTION_UI, "pager", SET_TEXT, config->pager, 0, sizeof(config->pager)},
        {SECTION_UI, "markdown", SET_BOOL, &config->markdown, 0, 0},
        {SECTION_UI, "prompt_spinner_goal", SET_SPINNER, config->prompt_spinner_goal, 0, 0},
        {SECTION_UI, "prompt_spinner_provider", SET_SPINNER, config->prompt_spinner_provider, 0, 0},
        {SECTION_UI, "prompt_spinner_tool", SET_SPINNER, config->prompt_spinner_tool, 0, 0},
        {SECTION_UI, "prompt_tool_spinner_off_delay_ms", SET_U32,
            &config->prompt_tool_spinner_off_delay_ms, 0, 60000},
        {SECTION_UI, "prompt_spinner_per_second", SET_U32, &config->prompt_spinner_per_second, 1,
            60},
        {SECTION_METRICS, "refresh_seconds", SET_U32, &config->metrics_refresh_seconds, 1,
            UINT32_MAX},
        {SECTION_IRC, "room_name", SET_TEXT, irc->room_name, 0, sizeof(irc->room_name)},
        {SECTION_IRC, "history_lines", SET_U32, &irc->history_lines, 1,
            SNAG_CONFIG_IRC_HISTORY_MAX},
        {SECTION_TOOL, "default_yield_ms", SET_U32, &config->default_yield_ms, 0, UINT32_MAX},
        {SECTION_TOOL, "max_wait_ms", SET_U32, &config->max_wait_ms, 1, UINT32_MAX},
        {SECTION_TOOL, "max_parallel_commands", SET_U32, &config->max_parallel_commands, 1,
            UINT32_MAX},
        {SECTION_TOOL, "default_timeout_ms", SET_U32, &config->default_timeout_ms, 0, UINT32_MAX},
        {SECTION_TOOL, "max_timeout_ms", SET_U32, &config->max_timeout_ms, 1, UINT32_MAX},
        {SECTION_TOOL, "display_output_bytes", SET_U32, &config->display_output_bytes, 0,
            UINT32_MAX},
        {SECTION_TOOL, "output_cache_bytes", SET_U32, &config->output_cache_bytes, 0,
            SNAG_CONFIG_OUTPUT_CACHE_MAX},
        {SECTION_TOOL, "tool_output_bytes", SET_U32, &config->tool_output_bytes, 1,
            SNAG_CONFIG_TOKEN_LIMIT_MAX}};

    if (state->section == SECTION_NONE || !*key || claim_key(state, key) < 0) goto invalid;
    if (state->section == SECTION_TOP) return top_setting(NULL, key, value) < 0 ? -1 : 0;
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        if (settings[i].section != state->section || strcmp(key, settings[i].key)) continue;
        void *target = settings[i].target;
        uint64_t min = settings[i].min, max = settings[i].max;
        switch (settings[i].kind) {
        case SET_HTTPS:
            if (strncmp(value, "https://", 8u) != 0 || !value[8]) goto invalid;
            return copy_value(target, (size_t)max, value);
        case SET_TEXT:
            return copy_value(target, (size_t)max, value);
        case SET_HEADER:
            return copy_header_value(target, (size_t)max, value);
        case SET_U32:
            return parse_u32(value, (uint32_t)min, (uint32_t)max, target);
        case SET_U64:
            return parse_u64(value, min, max, target);
        case SET_BOOL:
            return parse_bool(value, target);
        case SET_SPINNER:
            return parse_spinner(target, value);
        case SET_EFFORTS: {
            json_t *efforts = snag_json_load_strict(
                (const unsigned char *)value, strlen(value), SNAG_CONFIG_FILE_MAX, NULL, 0u);
            if (!snag_config_efforts_valid(efforts) || !json_array_size(efforts)) {
                json_decref(efforts);
                goto invalid;
            }
            *(json_t **)target = efforts;
            return 0;
        }
        }
    }
    switch (state->section) {
    case SECTION_SKILLS:
        if (!strcmp(key, "roots")) {
            json_t *roots = snag_json_load_strict((const unsigned char *)value,
                strlen(value), SNAG_CONFIG_FILE_MAX, NULL, 0u);
            bool valid = json_is_array(roots);
            for (size_t i = 0; valid && i < json_array_size(roots); ++i) {
                const char *path = json_string_value(json_array_get(roots, i));
                valid = path && *path && !strchr(path, '\n') && !strchr(path, '\r') &&
                    json_string_length(json_array_get(roots, i)) == strlen(path);
            }
            if (!valid) { json_decref(roots); goto invalid; }
            json_decref(config->skills_roots);
            config->skills_roots = roots;
            return 0;
        }
        break;
    case SECTION_PROVIDER:
        if (!strcmp(key, "auth")) {
            if (!strcmp(value, "api_key"))
                provider->auth = SNAG_AUTH_API_KEY;
            else if (!strcmp(value, "chatgpt"))
                provider->auth = SNAG_AUTH_CHATGPT;
            else if (!strcmp(value, "codex_token"))
                provider->auth = SNAG_AUTH_CODEX_TOKEN;
            else if (!strcmp(value, "meta"))
                provider->auth = SNAG_AUTH_META;
            else
                goto invalid;
            return 0;
        }
        if (!strcmp(key, "auto_compact_input_tokens")) {
            if (!strcmp(value, "auto")) {
                provider->auto_compact_input_tokens = SNAG_CONFIG_COMPACT_AUTO;
                return 0;
            }
            return parse_u32(value, 0, 4000000u, &provider->auto_compact_input_tokens);
        }
        if (!strcmp(key, "base_url"))
            return copy_base_url(provider->base_url, sizeof(provider->base_url), value);
        if (!strcmp(key, "api_key"))
            return snag_secret_source_parse(
                &provider->api_key, value, config->source_path, NULL, 0);
        if (!strcmp(key, "exact_token_count"))
            return parse_token_count(value, &provider->exact_token_count);
        break;
    case SECTION_UI:
        if (!strcmp(key, "color")) {
            const char *const names[] = {"auto", "always", "never"};
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
                if (!strcmp(value, names[i])) {
                    config->color = (enum snag_color_mode)i;
                    return 0;
                }
        }
        if (!strcmp(key, "resume_history_turns"))
            return snag_parse_count(value, &config->resume_history_turns);
        if (!strcmp(key, "prompt"))
            return copy_value(config->prompt, sizeof(config->prompt), value) < 0
                       ? -1
                       : parse_prompt(config->prompt, 3u, NULL, 0u, NULL);
        break;
    case SECTION_IRC:
        if (!strcmp(key, "client")) {
            if (irc->client_count >= SNAG_CONFIG_IRC_CLIENT_MAX) goto invalid;
            for (size_t i = 0; i < irc->client_count; ++i)
                if (!strcmp(irc->clients[i], value)) goto invalid;
            if (copy_value(irc->clients[irc->client_count], sizeof(irc->clients[0]), value) < 0)
                return -1;
            ++irc->client_count;
            return 0;
        }
        if (!strcmp(key, "listen")) {
            if (copy_value(irc->listen, sizeof(irc->listen), value) < 0) return -1;
            irc->listen_explicit = true;
            return 0;
        }
        if (!strcmp(key, "model_nick") || !strcmp(key, "operator_nick")) {
            bool model = !strcmp(key, "model_nick");
            if (copy_value(model ? irc->model_nick : irc->operator_nick, sizeof(irc->model_nick),
                    value) < 0)
                return -1;
            if (model)
                irc->model_nick_implicit = false;
            else
                irc->operator_nick_implicit = false;
            return 0;
        }
        break;
    case SECTION_TOOL:
        if (!strcmp(key, "shell")) {
            if (!snag_path_root_len(value)) goto invalid;
            char *copy = snag_strdup_checked(value, SNAG_CONFIG_PATH_MAX);
            if (!copy) return -1;
            free(config->shell);
            config->shell = copy;
            return 0;
        }
        if (!strcmp(key, "secret")) {
            if (snag_config_add_secret(config, value, config->source_path, NULL, 0u) < 0)
                goto invalid;
            return 0;
        }
        break;
    case SECTION_RULE: {
        json_t *rule = state->rules ? json_array_get(state->rules, state->rule_index) : NULL;
        json_t *text;
        if (!rule) goto invalid;
        if (!strcmp(key, "action") || !strcmp(key, "message")) {
            /* Rule messages may be JSON-quoted strings so escapes and newlines
             * survive; match/action stay plain values. Anything else (chains,
             * jumps, thresholds, templates, helper verbs) was removed in 0.99.8
             * and fails load loudly instead of becoming silent policy. */
            if (!strcmp(key, "message") && value[0] == '"') {
                char message_error[128];
                text = snag_json_load_strict((const unsigned char *)value, strlen(value),
                    SNAG_MAX_EVENT_LINE, message_error, sizeof(message_error));
                if (!text || !json_is_string(text)) {
                    json_decref(text);
                    goto invalid;
                }
            } else {
                text = json_string(value);
            }
            if (!text || json_object_set_new(rule, key, text) < 0) return -1;
            return 0;
        }
        if (!strcmp(key, "match")) {
            char json_error[128];
            json_t *parsed = snag_json_load_strict((const unsigned char *)value, strlen(value),
                SNAG_MAX_EVENT_LINE, json_error, sizeof(json_error));
            if (!parsed || !json_is_object(parsed) || json_object_size(parsed) == 0u) {
                json_decref(parsed);
                goto invalid;
            }
            return json_object_set_new(rule, key, parsed) < 0 ? -1 : 0;
        }
        break;
    }
    default:
        break;
    }
invalid:
    return snag_errno(EINVAL);
}

static void
free_parse_state(struct parse_state *state)
{
    json_decref(state->rules);
    state->rules = NULL;
    free(state->models);
    state->models = NULL;
}

static int
parse_file(struct snag_config *config, char *text, char *error, size_t error_size)
{
    struct parse_state state;
    char *line = text;
    unsigned int number = 1u;

    memset(&state, 0, sizeof(state));
    state.config = config;
    /* The settings table borrows the current alias row even outside an alias
     * section, so the growable list starts allocated. */
    state.model_capacity = 8u;
    state.models = malloc(state.model_capacity * sizeof(*state.models));
    if (!state.models) return -1;
    /* A present file has only its declared providers, including zero. */
    for (size_t i = 0; i < config->provider_count; ++i) {
        snag_secret_source_free(&config->providers[i].api_key);
        free(config->providers[i].models);
    }
    if (config->providers)
        memset(config->providers, 0, config->provider_capacity * sizeof(*config->providers));
    config->provider_count = 0u;
    for (;;) {
        char *next = strchr(line, '\n');
        char *clean;
        if (next) *next = '\0';
        clean = trim(line);
        if (*clean && *clean != '#' && *clean != ';') {
            size_t len = strlen(clean);
            int rc;
            if (clean[0] == '[') {
                if (len < 3u || clean[len - 1u] != ']')
                    rc = -1;
                else {
                    clean[len - 1u] = '\0';
                    rc = set_section(&state, clean + 1u);
                    /* Every section is unique; only its current keys can repeat. */
                    memset(state.seen_keys, 0, sizeof(state.seen_keys));
                }
            } else {
                char *equal = strchr(clean, '=');
                rc = -1;
                if (equal) {
                    *equal = '\0';
                    rc = parse_setting(&state, trim(clean), trim(equal + 1u));
                } else
                    errno = EINVAL;
            }
            if (rc < 0) {
                snag_errorf(error, error_size,
                    "invalid configuration at line %u; check named [provider NAME] or [mcp NAME], "
                    "api_key with ${ENV}, quoted literal or path, and repeatable tool secret",
                    number);
                free_parse_state(&state);
                return -1;
            }
        }
        if (!next) break;
        line = next + 1u;
        ++number;
    }
    for (size_t i = 0; i < state.model_count; ++i) {
        struct snag_provider_config *provider = NULL;
        struct snag_provider_model *models;
        for (size_t j = 0; j < config->provider_count; ++j)
            if (strcmp(config->providers[j].name, state.models[i].provider) == 0)
                provider = &config->providers[j];
        if (!provider || !state.models[i].model.upstream[0]) {
            snag_errorf(error, error_size,
                "model-alias %s/%s needs a configured provider and one real upstream target",
                state.models[i].provider, state.models[i].model.name);
            free_parse_state(&state);
            return -1;
        }
        models = realloc(provider->models, (provider->model_count + 1u) * sizeof(*models));
        if (!models) {
            free_parse_state(&state);
            return -1;
        }
        provider->models = models;
        provider->models[provider->model_count++] = state.models[i].model;
    }
    {
        json_t *definition = json_object();
        if (!definition) {
            free_parse_state(&state);
            return -1;
        }
        if (state.rules) {
            if (json_object_set_new(definition, "rules", state.rules) < 0) {
                free_parse_state(&state);
                json_decref(definition);
                return -1;
            }
            state.rules = NULL;
        }
        snag_rules_free(config->rules);
        config->rules = snag_rules_compile(definition, error, error_size);
        json_decref(definition);
        if (!config->rules) {
            free_parse_state(&state);
            return -1;
        }
    }
    free_parse_state(&state);
    return 0;
}

char *
snag_config_path(const char *explicit_path, const char *dotdir, char *error, size_t error_size)
{
    struct snag_buf path;
    char *result = NULL;

    if (explicit_path) {
        if (!snag_path_root_len(explicit_path) || strlen(explicit_path) > SNAG_CONFIG_PATH_MAX) {
            (void)snag_fail(error, error_size, EINVAL,
                "--config requires an absolute path within the supported limit");
            return NULL;
        }
        result = snag_strdup_checked(explicit_path, SNAG_CONFIG_PATH_MAX);
        if (result) snag_path_slashes(result);
        if (!result) snag_errorf(error, error_size, "configuration path is unavailable");
        return result;
    }
    snag_buf_init(&path, SNAG_CONFIG_PATH_MAX);
    if (!snag_path_root_len(dotdir)) goto invalid;
    if (snag_buf_printf(&path, "%s/config.ini", dotdir) < 0) goto unavailable;
    if (snag_buf_terminate(&path) < 0) goto unavailable;
    result = (char *)path.data;
    path.data = NULL;
    snag_buf_free(&path);
    return result;
invalid:
    (void)snag_fail(error, error_size, EINVAL, "configuration requires an absolute dotdir");
    snag_buf_free(&path);
    return NULL;
unavailable:
    snag_errorf(error, error_size, "configuration path exceeds the supported limit");
    snag_buf_free(&path);
    return NULL;
}

static int
read_config(const char *path, bool require_file, struct snag_buf *text, snag_file_info *file_stat,
    bool *private_file, struct snag_permissions *permissions, char *error, size_t error_size)
{
    snag_file_info st;
    int fd;
    int rc = -1;

    fd = snag_open_read_security_at(-1, path, false);
    if (fd < 0 && !permissions && errno == EACCES) fd = snag_open_read(path, false);
    if (fd < 0) {
        if (!require_file && errno == ENOENT) return 1;
        return snag_errorf(
            error, error_size, "cannot open configuration %s: %s", path, strerror(errno));
    }
    if (snag_fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > SNAG_CONFIG_FILE_MAX) {
        (void)snag_fail(error, error_size, EINVAL,
            "configuration must be a regular file no larger than 64 KiB");
        goto out;
    }
    if (file_stat) *file_stat = st;
    if (permissions && snag_permissions_capture(fd, permissions) < 0) {
        snag_errorf(
            error, error_size, "cannot retain configuration permissions: %s", strerror(errno));
        goto out;
    }
    if (private_file) {
        struct snag_file_privacy privacy;
        int saved = errno;
        *private_file =
            snag_fd_privacy(fd, &privacy) == 0 && privacy.effective_owner && privacy.private_access;
        errno = saved;
    }
    int read_rc = snag_buf_read(text, fd);
    if (read_rc < 0) {
        snag_errorf(error, error_size,
            read_rc == -2 ? "configuration exceeds 64 KiB" : "cannot read configuration: %s",
            strerror(errno));
        goto out;
    }
    if (!snag_utf8_valid(text->data, text->len, true)) {
        (void)snag_fail(
            error, error_size, EILSEQ, "configuration must be valid UTF-8 without NUL bytes");
        goto out;
    }
    if (snag_buf_terminate(text) < 0) {
        snag_errorf(error, error_size, "cannot terminate configuration buffer");
        goto out;
    }
    rc = 0;
out: {
    int saved = errno;
    (void)close(fd);
    errno = saved;
}
    return rc;
}

int
snag_config_top(const char *path, struct snag_top_settings *settings, char *error, size_t size)
{
    struct snag_buf text = {.max = SNAG_CONFIG_FILE_MAX + 1u};
    int rc = -1;
    int loaded = read_config(path, false, &text, NULL, NULL, NULL, error, size);
    if (loaded > 0) return 0;
    if (loaded < 0) goto done;
    bool selected = false, found = false, legacy = false;
    unsigned int seen = 0u, number = 0u;
    for (char *line = (char *)text.data; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        ++number;
        char *clean = trim(line);
        if (*clean == '[') {
            char *end = strchr(clean, ']');
            if (end) *end = '\0';
            selected = end && !strcmp(trim(clean + 1), "top");
            if (selected && found) goto invalid;
            found |= selected;
        } else if (selected && *clean && *clean != '#' && *clean != ';') {
            char *equal = strchr(clean, '=');
            if (!equal) goto invalid;
            *equal++ = '\0';
            const char *key = trim(clean), *value = trim(equal);
            if (!strcmp(key, "fields")) legacy = strlen(value) == SNAG_TOP_FIELDS + 1u;
            int k = top_setting(settings, key, value);
            if (k < 0 || (seen & (1u << k))) goto invalid;
            seen |= 1u << k;
        }
        line = next;
        continue;
invalid:
        snag_fail(error, size, EINVAL, "invalid [top] configuration at line %u", number);
        goto done;
    }
    if (legacy) {
        if (seen & (1u << 1u))
            settings->sort = settings->sort == 8u ? 7u : settings->sort == 7u ? 5u : settings->sort;
        if (seen & (1u << 2u))
            settings->visible = (settings->visible & 127u) | ((settings->visible & 256u) >> 1u);
        if (!settings->visible) settings->visible = (1u << SNAG_TOP_FIELDS) - 1u;
    }
    if (settings->sort >= SNAG_TOP_FIELDS || settings->visible >= (1u << SNAG_TOP_FIELDS)) {
        snag_errorf(error, size, "invalid monitor field settings");
        goto done;
    }
    rc = 0;
done:
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    return rc;
}

int
snag_config_terminal(const char *explicit_path, const char *dotdir, char *downloads,
    size_t capacity, enum snag_clipboard_policy *clipboard, char *error, size_t error_size)
{
    char *path = snag_config_path(explicit_path, dotdir, error, error_size);
    if (!path) return -1;
    struct snag_buf text;
    snag_buf_init(&text, SNAG_CONFIG_FILE_MAX + 1u);
    int rc = -1;
    *clipboard = SNAG_CLIP_NATIVE;
    if (!snag_strcpy(downloads, capacity, "~/Downloads")) goto done;
    int loaded =
        read_config(path, explicit_path != NULL, &text, NULL, NULL, NULL, error, error_size);
    if (loaded < 0) goto done;
    if (loaded == 1) {
        rc = 0;
        goto done;
    }
    bool terminal = false, seen_section = false, seen_dir = false, seen_clipboard = false;
    char *line = (char *)text.data;
    for (unsigned int number = 1u; line; ++number) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        char *clean = trim(line);
        if (*clean == '[') {
            terminal = !strcmp(clean, "[terminal]");
            if (terminal && seen_section) goto invalid;
            if (terminal) seen_section = true;
        } else if (terminal && *clean && *clean != '#' && *clean != ';') {
            char *equal = strchr(clean, '=');
            if (!equal) goto invalid;
            *equal = '\0';
            const char *key = trim(clean), *value = trim(equal + 1u);
            if (!strcmp(key, "clipboard")) {
                if (seen_clipboard || parse_clipboard(value, clipboard) < 0) goto invalid;
                seen_clipboard = true;
            } else if (!strcmp(key, "download_dir")) {
                if (seen_dir || copy_value(downloads, capacity, value) < 0) goto invalid;
                seen_dir = true;
            } else
                goto invalid;
        }
        line = next;
        continue;
    invalid:
        (void)snag_fail(
            error, error_size, EINVAL, "invalid [terminal] configuration at line %u", number);
        goto done;
    }
    rc = 0;
done:
    free(path);
    snag_buf_free(&text);
    return rc;
}

int
snag_config_shell_validate(const char *shell, char *error, size_t error_size)
{
    char *resolved;
    snag_file_info st;
    if (!shell || !snag_path_root_len(shell)) goto invalid;
    resolved = snag_realpath(shell);
    if (!resolved) goto invalid;
    if (strlen(resolved) > SNAG_CONFIG_PATH_MAX || snag_stat(resolved, &st) < 0 ||
        !S_ISREG(st.st_mode) || snag_file_executable(resolved) < 0) {
        free(resolved);
        goto invalid;
    }
    /* Preserve symlink-selected shell personalities (for example BusyBox sh). */
    free(resolved);
    return 0;
invalid:
    return snag_fail(
        error, error_size, EINVAL, "configured shell must resolve to an executable regular file");
}

static int
validate_shell(struct snag_config *config, char *error, size_t error_size)
{
    return snag_config_shell_validate(config->shell, error, error_size);
}

static bool
config_has_literals(const struct snag_config *config)
{
    for (size_t i = 0; i < config->provider_count; ++i)
        if (config->providers[i].api_key.kind == SNAG_SECRET_LITERAL) return true;
    for (size_t i = 0; i < config->secret_count; ++i)
        if (config->secrets[i].kind == SNAG_SECRET_LITERAL) return true;
    return false;
}

static int
validate_config(struct snag_config *config, bool private_file, bool managed,
    char *error, size_t error_size)
{
    if (config_has_literals(config) && !private_file)
        return snag_fail(error, error_size, EACCES,
            "literal secrets require an owner-private configuration file (0600)");
    for (size_t i = 0; i < config->provider_count; ++i) {
        const struct snag_provider_config *provider = &config->providers[i];
        if (provider->primary_daybreak && (!managed || provider->auth != SNAG_AUTH_CHATGPT ||
                strcmp(provider->name, "codex") || strcmp(provider->name, config->provider) ||
                provider->fallback_daybreak || config->fallback_model[0])) {
            return snag_fail(error, error_size, EINVAL,
                "primary_daybreak requires a fixed managed Codex primary");
        }
        if (config->providers[i].fallback_daybreak &&
            config->providers[i].auth != SNAG_AUTH_CHATGPT)
            return snag_fail(error, error_size, EINVAL,
                "fallback_daybreak requires a direct ChatGPT subscription");
        if (snag_auth_uses_codex(config->providers[i].auth) &&
            (strcmp(config->providers[i].base_url, SNAG_CHATGPT_BASE) != 0 ||
                config->providers[i].api_key.kind != SNAG_SECRET_NONE)) {
            return snag_fail(error, error_size, EINVAL,
                "Codex authentication requires " SNAG_CHATGPT_BASE " and no api_key");
        }
        if (config->providers[i].auth == SNAG_AUTH_META &&
            (!snag_is_meta_base(config->providers[i].base_url) ||
                config->providers[i].api_key.kind != SNAG_SECRET_NONE)) {
            return snag_fail(error, error_size, EINVAL,
                "meta authentication requires " SNAG_META_BASE_BARE "[/v1] and no api_key");
        }
    }
    for (size_t i = 0; i < config->model_limit_count; ++i) {
        const struct snag_model_limit_config *limit = &config->model_limits[i];
        if (!snag_config_provider(config, limit->provider) ||
            (!limit->context_window_tokens && !limit->max_input_tokens &&
                !limit->max_output_tokens && !limit->image_tokens && !limit->reasoning_efforts &&
                !limit->steering[0] && !limit->execution_present) ||
            (limit->context_window_tokens && limit->max_output_tokens &&
                limit->max_output_tokens >= limit->context_window_tokens)) {
            return snag_fail(error, error_size, EINVAL, "invalid model-limit section for %s/%s",
                limit->provider, limit->model);
        }
        if (limit->steering[0] && strcmp(limit->steering, "mentions") != 0 &&
            strcmp(limit->steering, "all") != 0) {
            return snag_fail(error, error_size, EINVAL, "invalid model-limit steering for %s/%s",
                limit->provider, limit->model);
        }
        if (((limit->execution_present &
                 (SNAG_MODEL_EXEC_DEFAULT_YIELD | SNAG_MODEL_EXEC_MAX_WAIT)) ==
                    (SNAG_MODEL_EXEC_DEFAULT_YIELD | SNAG_MODEL_EXEC_MAX_WAIT) &&
                limit->default_yield_ms > limit->max_wait_ms) ||
            ((limit->execution_present &
                 (SNAG_MODEL_EXEC_DEFAULT_TIMEOUT | SNAG_MODEL_EXEC_MAX_TIMEOUT)) ==
                    (SNAG_MODEL_EXEC_DEFAULT_TIMEOUT | SNAG_MODEL_EXEC_MAX_TIMEOUT) &&
                limit->default_timeout_ms > limit->max_timeout_ms)) {
            return snag_fail(error, error_size, EINVAL,
                "invalid model-limit execution range for %s/%s", limit->provider, limit->model);
        }
    }
    if (config->default_timeout_ms > config->max_timeout_ms) {
        return snag_fail(
            error, error_size, EINVAL, "tool default_timeout_ms cannot exceed max_timeout_ms");
    }
    if (validate_shell(config, error, error_size) < 0) return -1;
    const struct snag_audio_config *audio = &config->audio;
    const struct snag_provider_config *audio_provider =
        snag_config_provider(config, audio->provider);
    if (audio->provider[0] && !audio_provider) {
        snag_errorf(error, error_size, "audio provider is not configured");
        errno = EINVAL;
        return -1;
    }
    if (audio->conversation_model[0]) {
        if (audio->realtime_model[0] || !snag_path_root_len(audio->voice_assets))
            return snag_fail(error, error_size, EINVAL,
                "audio conversation_model requires absolute voice_assets and no realtime_model");
    } else if (audio->voice_assets[0] || audio->provider_transcription) {
        return snag_fail(error, error_size, EINVAL,
            "audio voice_assets and provider_transcription require conversation_model");
    }
    if (audio->transcription_provider[0] &&
        (!audio->provider_transcription ||
            !snag_config_provider(config, audio->transcription_provider))) {
        return snag_fail(error, error_size, EINVAL,
            "audio transcription_provider requires provider_transcription "
            "and a configured provider");
    }
    if (config->provider[0] && !snag_config_provider(config, config->provider)) {
        return snag_fail(error, error_size, EINVAL, "configured agent provider is not defined");
    }
    return 0;
}

static int
load_config_file(struct snag_config *config, const char *explicit_path, const char *dotdir,
    const char *sha256, char *error, size_t error_size)
{
    char *owned_path = NULL;
    const char *path = explicit_path;
    snag_file_info file_stat;
    int read_rc;
    int rc = -1;

    if (!config->shell || !config->providers || !config->model_limits)
        return snag_fail(error, error_size, ENOMEM, "cannot initialize configuration defaults");
    owned_path = snag_config_path(explicit_path, dotdir, error, error_size);
    if (!owned_path) return -1;
    path = owned_path;
    (void)snag_strcpy(config->source_path, sizeof(config->source_path), path);
    struct snag_buf text = {.max = SNAG_CONFIG_FILE_MAX + 1u};
    bool private_file = false;
    read_rc = read_config(
        path, explicit_path != NULL, &text, &file_stat, &private_file, NULL, error, error_size);
    if (read_rc < 0) goto out;
    if (sha256) {
        char actual[SNAG_SHA256_HEX_LEN + 1u];
        snag_sha256_hex(text.data, text.len, actual);
        if (read_rc || !private_file || strcmp(actual, sha256)) {
            (void)snag_fail(error, error_size, ESTALE, "managed configuration snapshot changed");
            goto out;
        }
    }
    if (read_rc == 0 && parse_file(config, (char *)text.data, error, error_size) < 0) goto out;
    rc = validate_config(config, read_rc != 0 || private_file, sha256 != NULL, error, error_size);
    if (rc == 0 && dotdir) {
        for (size_t i = 0u; i < config->provider_count; ++i) {
            struct snag_provider_config *provider = &config->providers[i];
            int n = snprintf(provider->ca_bundle, sizeof(provider->ca_bundle),
                "%s/ca/%s.pem", dotdir, provider->name);
            if (n < 0 || (size_t)n >= sizeof(provider->ca_bundle)) {
                rc = snag_fail(error, error_size, ENAMETOOLONG,
                    "provider CA bundle path is too long");
                break;
            }
        }
    }
out:
    free(owned_path);
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    return rc;
}

int
snag_config_load(struct snag_config *config, const char *path, const char *dotdir,
    char *error, size_t error_size)
{
    return load_config_file(config, path, dotdir, NULL, error, error_size);
}

int
snag_config_load_snapshot(struct snag_config *config, const char *path, const char *dotdir,
    const char *sha256, char *error, size_t error_size)
{
    return load_config_file(config, path, dotdir, sha256, error, error_size);
}

static bool
same_file(const snag_file_info *left, const snag_file_info *right)
{
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
           left->st_size == right->st_size && left->st_mtime == right->st_mtime &&
           left->st_mode == right->st_mode;
}

static int
validate_config_text(const struct snag_buf *text, const char *path, bool private_file, char *error,
    size_t error_size)
{
    struct snag_config candidate;
    char *copy;
    int rc = -1;

    copy = malloc(text->len + 1u);
    if (!copy) return -1;
    memcpy(copy, text->data, text->len);
    copy[text->len] = '\0';
    snag_config_init(&candidate);
    (void)snag_strcpy(candidate.source_path, sizeof(candidate.source_path), path);
    if (!candidate.shell || !candidate.providers || !candidate.model_limits) {
        snag_errorf(error, error_size, "cannot initialize configuration defaults");
        goto out;
    }
    if (parse_file(&candidate, copy, error, error_size) < 0) goto out;
    rc = validate_config(&candidate, private_file, false, error, error_size);
out:
    snag_config_free(&candidate);
    snag_secret_clear(copy, text->len);
    free(copy);
    return rc;
}

static int
provider_settings(struct snag_buf *output, const struct snag_provider_config *p)
{
    const char *auth = p->auth == SNAG_AUTH_CODEX_TOKEN ? "codex_token"
                       : p->auth == SNAG_AUTH_CHATGPT   ? "chatgpt"
                       : p->auth == SNAG_AUTH_META      ? "meta"
                                                        : "api_key";
    if (snag_buf_printf(output,
            "auth = %s\nbase_url = %s\nnative_compaction = %s\nparallel_tool_calls = %s\n", auth,
            p->base_url, p->native_compaction ? "true" : "false",
            p->parallel_tool_calls ? "true" : "false") < 0)
        return -1;
    if (p->fallback_daybreak && snag_buf_printf(output, "fallback_daybreak = true\n") < 0)
        return -1;
    return p->api_key.kind == SNAG_SECRET_NONE
               ? 0
               : snag_buf_printf(output, "api_key = %s\n", p->api_key.expression);
}

static const char *const model_setting_keys[] = {"provider", "model", "reasoning_effort"};

static int
append_missing_settings(struct snag_buf *out, const bool *seen, const char *const *keys,
    const char *const *values, size_t count)
{
    if (out->len && out->data[out->len - 1u] != '\n' && snag_buf_putc(out, '\n') < 0) return -1;
    for (size_t i = 0u; i < count; ++i)
        if (!seen[i] && snag_buf_printf(out, "%s = %s\n", keys[i], values[i]) < 0) return -1;
    return 0;
}

/* Walk original bytes once per edit. Provider blocks are replaced at their
 * heading; model assignments retain their individual line endings. */
static int
replace_settings(const struct snag_buf *input, struct snag_buf *output,
    const struct snag_provider_config *provider, const char *section, const char *const *keys,
    const char *const *values, size_t count)
{
    size_t at = 0u;
    bool selected = false, found = false, seen[9] = {false};

    while (at < input->len) {
        const unsigned char *line = input->data + at;
        const unsigned char *newline = memchr(line, '\n', input->len - at);
        size_t content = newline ? (size_t)(newline - line) : input->len - at;
        size_t len = content + (newline != NULL);
        char copy[SNAG_CONFIG_FILE_MAX + 1u];
        memcpy(copy, line, content);
        copy[content] = '\0';
        char *s = trim(copy);
        bool replaced = false;

        if (provider && *s == '[') {
            char *close = strchr(s, ']');
            selected = false;
            if (close) {
                *close = '\0';
                s = trim(s + 1);
                selected =
                    strncmp(s, "provider ", 9u) == 0 && strcmp(trim(s + 9), provider->name) == 0;
            }
            if (snag_buf_append(output, line, content) < 0 || snag_buf_putc(output, '\n') < 0 ||
                (selected && provider_settings(output, provider) < 0))
                return -1;
            found |= selected;
            replaced = true;
        } else if (!provider && *s == '[' && strlen(s) > 1u && s[strlen(s) - 1u] == ']') {
            s[strlen(s) - 1u] = '\0';
            char *heading = trim(s + 1u);
            bool matches = !strcmp(heading, section);
            if (!strncmp(heading, "model-limit ", 12u) && !strncmp(section, "model-limit ", 12u))
                matches = !strcmp(trim(heading + 12u), section + 12u);
            if (matches) {
                selected = found = true;
            } else if (selected) {
                if (append_missing_settings(output, seen, keys, values, count) < 0) return -1;
                selected = false;
            }
        } else if (selected) {
            char *equal = strchr(s, '=');
            if (equal) {
                *equal = '\0';
                s = trim(s);
                if (provider) {
                    replaced = snag_string_in(s, "auth base_url api_key native_compaction "
                                                 "parallel_tool_calls leading_instructions "
                                                 "fallback_daybreak");
                } else {
                    size_t ending = newline ? 1u + (content && line[content - 1u] == '\r') : 0u;
                    for (size_t i = 0u; i < count; ++i) {
                        if (strcmp(s, keys[i]) != 0) continue;
                        if (snag_buf_printf(output, "%s = %s", s, values[i]) < 0 ||
                            snag_buf_append(output, line + len - ending, ending) < 0)
                            return -1;
                        seen[i] = replaced = true;
                        break;
                    }
                }
            }
        }
        if (!replaced && snag_buf_append(output, line, len) < 0) return -1;
        at += len;
    }
    if (provider) {
        if (!found && (snag_buf_printf(output, "\n[provider %s]\n", provider->name) < 0 ||
                          provider_settings(output, provider) < 0))
            return -1;
    } else {
        if (!found) {
            if ((output->len && output->data[output->len - 1u] != '\n' &&
                    snag_buf_putc(output, '\n') < 0) ||
                snag_buf_printf(output, "[%s]\n", section) < 0)
                return -1;
        }
        if ((!found || selected) && append_missing_settings(output, seen, keys, values, count) < 0)
            return -1;
    }
    return 0;
}

int
snag_config_validate_provider(
    const struct snag_provider_config *provider, char *error, size_t error_size)
{
    int rc = -1;
    if (!provider || !snag_config_name_valid(provider->name) ||
        ((snag_auth_uses_codex(provider->auth) || provider->auth == SNAG_AUTH_META) &&
            ((snag_auth_uses_codex(provider->auth) &&
                 strcmp(provider->base_url, SNAG_CHATGPT_BASE)) ||
                (provider->auth == SNAG_AUTH_META && !snag_is_meta_base(provider->base_url)) ||
                provider->api_key.kind != SNAG_SECRET_NONE)))
        return snag_errorf(error, error_size, "invalid provider or ChatGPT endpoint");
    struct snag_buf text = {.max = SNAG_CONFIG_FILE_MAX};
    if (snag_buf_printf(&text, "[provider %s]\n", provider->name) == 0 &&
        provider_settings(&text, provider) == 0)
        rc = validate_config_text(&text, "/config.ini", true, error, error_size);
    snag_secret_clear(text.data, text.len);
    snag_buf_free(&text);
    return rc;
}

static int
save_config_settings(const char *path, bool allow_create, const char *provider, const char *model,
    const char *effort, const struct snag_provider_config *provider_config, uint64_t context_tokens,
    bool save_model, const char *fallback, const struct snag_top_settings *top,
    char *error, size_t error_size)
{
    snag_file_info before;
    snag_file_info current;
    struct snag_permissions permissions = {0};
    struct snag_directory_lock directory_lock = {.fd = -1};
    char id[SNAG_ID_HEX_LEN + 1u];
    char temp[64] = {0};
    char leaf[SNAG_NAME_MAX_BYTES + 1u];
    char *path_copy = NULL;
    char *slash;
    int parent_fd = -1;
    int fd = -1;
    int read_rc;
    int rc = -1;
    int saved;

    memset(&before, 0, sizeof(before));
    struct snag_buf input = {.max = SNAG_CONFIG_FILE_MAX + 1u};
    struct snag_buf output = {.max = SNAG_CONFIG_FILE_MAX};
    if (!snag_path_root_len(path) || strlen(path) > SNAG_CONFIG_PATH_MAX ||
        (!top && !fallback && (!provider ||
        !*provider || strlen(provider) > SNAG_CONFIG_PROVIDER_NAME_MAX || !model ||
        (!provider_config && !*model) || strlen(model) >= SNAG_CONFIG_MODEL_MAX || !effort ||
        !*effort || strlen(effort) >= SNAG_CONFIG_EFFORT_MAX || strchr(provider, '\n') ||
        strchr(provider, '\r') || strchr(model, '\n') || strchr(model, '\r') ||
        strchr(effort, '\n') || strchr(effort, '\r')))) {
        (void)snag_fail(error, error_size, EINVAL, "refusing to save invalid model settings");
        goto out;
    }
    path_copy = snag_strdup_checked(path, SNAG_CONFIG_PATH_MAX);
    if (!path_copy) goto out;
    slash = strrchr(path_copy, '/');
    if (!slash || !slash[1]) {
        (void)snag_fail(error, error_size, EINVAL, "configuration path has no file name");
        goto out;
    }
    if (strlen(slash + 1u) > SNAG_NAME_MAX_BYTES) {
        (void)snag_fail(error, error_size, ENAMETOOLONG, "configuration file name is too long");
        goto out;
    }
    memcpy(leaf, slash + 1u, strlen(slash + 1u) + 1u);
    if ((size_t)(slash - path_copy) < snag_path_root_len(path_copy))
        slash[1] = '\0';
    else
        *slash = '\0';
    parent_fd = snag_open_read(path_copy, true);
    if (parent_fd < 0) {
        snag_errorf(error, error_size, "cannot open configuration directory: %s", strerror(errno));
        goto out;
    }
    /* Serialize cooperating writers without a second persistent state file. */
    if (snag_directory_lock_acquire(parent_fd, &directory_lock) < 0) {
        snag_errorf(error, error_size, "configuration directory is being updated; try again");
        goto out;
    }
    bool private_file = false;
    read_rc = read_config(
        path, !allow_create, &input, &before, &private_file, &permissions, error, error_size);
    if (read_rc < 0) goto out;
    const char *values[9] = {provider, model, effort};
    const char *const context_keys[] = {"context_window_tokens"};
    const char *const *keys = model_setting_keys;
    char context_section[SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_MODEL_MAX + 16u];
    char tokens[32];
    const char *section = "agent";
    size_t count = 3u;
    char top_values[5][32];
    if (top) {
        const long numbers[] = {
            top->delay_ms, top->sort, top->visible, top->color, top->extra_width};
        for (size_t i = 0u; i < 5u; ++i) {
            snprintf(top_values[i], sizeof(top_values[i]), "%ld", numbers[i]);
            values[i] = top_values[i];
        }
        values[5] = top->reverse ? "true" : "false";
        values[6] = top->highlight ? "true" : "false";
        values[7] = top->commands ? "true" : "false";
        values[8] = top->fields;
        keys = top_keys;
        count = 9u;
        section = "top";
        for (size_t i = 0u; i < count; ++i) {
            if (top_setting(NULL, keys[i], values[i]) < 0) {
                snag_fail(error, error_size, EINVAL, "invalid top preferences");
                goto out;
            }
        }
    }
    if (fallback) {
        static const char *const fallback_keys[] = {"fallback_model"};
        keys = fallback_keys;
        values[0] = fallback;
        count = 1u;
    }
    if (context_tokens) {
        (void)snprintf(
            context_section, sizeof(context_section), "model-limit %s/%s", provider, model);
        (void)snprintf(tokens, sizeof(tokens), "%llu", (unsigned long long)context_tokens);
        section = context_section;
        keys = context_keys;
        values[0] = tokens;
        count = 1u;
    }
    if (replace_settings(&input, &output, context_tokens ? NULL : provider_config, section, keys,
            values, count) < 0) {
        snag_errorf(error, error_size, "configuration update exceeds 64 KiB");
        goto out;
    }
    if (context_tokens && read_rc != 0 && provider_config &&
        (snag_buf_printf(&output, "\n[provider %s]\n", provider_config->name) < 0 ||
            provider_settings(&output, provider_config) < 0))
        goto out;
    if (provider_config && *model && !context_tokens) {
        struct snag_buf selected = {.max = SNAG_CONFIG_FILE_MAX};
        if (replace_settings(&output, &selected, NULL, section, keys, values, count) < 0) {
            snag_buf_free(&selected);
            goto out;
        }
        snag_buf_free(&output);
        output = selected;
    }
    if (context_tokens && save_model) {
        struct snag_buf selected = {.max = SNAG_CONFIG_FILE_MAX};
        const char *model_values[] = {provider, model, effort};
        if (replace_settings(&output, &selected, NULL, "agent", model_setting_keys,
                model_values, 3u) < 0) {
            snag_buf_free(&selected);
            goto out;
        }
        snag_buf_free(&output);
        output = selected;
    }
    if (validate_config_text(&output, path, read_rc != 0 || private_file, error, error_size) < 0)
        goto out;
    if (snag_random_id(id) < 0) goto out;
    (void)snprintf(temp, sizeof(temp), ".snajpagent-config-%s.tmp", id);
    fd = snag_create_private_at(parent_fd, temp, true);
    if (fd < 0 || (read_rc == 0 && snag_permissions_apply(fd, &permissions) < 0) ||
        snag_write_full(fd, output.data, output.len) < 0 || snag_sync_file(fd) < 0) {
        saved = errno;
        snag_errorf(error, error_size, "cannot write configuration: %s", strerror(saved));
        errno = saved;
        goto out;
    }
    if (close(fd) < 0) {
        fd = -1;
        snag_errorf(error, error_size, "cannot close configuration: %s", strerror(errno));
        goto out;
    }
    fd = -1;
    if (read_rc == 0) {
        int original = snag_open_read_security_at(parent_fd, leaf, false);
        bool unchanged = original >= 0 && snag_fstat(original, &current) == 0 &&
                         same_file(&before, &current) &&
                         snag_permissions_match(original, &permissions) == 1;
        if (original >= 0) (void)close(original);
        if (!unchanged) {
            (void)snag_fail(
                error, error_size, EAGAIN, "configuration changed while it was being saved");
            goto out;
        }
    } else if (snag_lstat_at(parent_fd, leaf, &current) == 0 || errno != ENOENT) {
        (void)snag_fail(
            error, error_size, EAGAIN, "configuration appeared while it was being saved");
        goto out;
    }
    if (snag_rename_at(parent_fd, temp, parent_fd, leaf) < 0 || snag_sync_dir(parent_fd) < 0) {
        saved = errno;
        snag_errorf(error, error_size, "cannot install configuration: %s", strerror(saved));
        errno = saved;
        goto out;
    }
    temp[0] = '\0';
    rc = 0;
out:
    saved = errno;
    if (fd >= 0) (void)close(fd);
    if (parent_fd >= 0) {
        if (temp[0]) (void)snag_unlink_at(parent_fd, temp, false);
        if (snag_directory_lock_release(&directory_lock) < 0 && rc == 0) {
            saved = errno;
            snag_errorf(
                error, error_size, "cannot unlock configuration directory: %s", strerror(saved));
            rc = -1;
        }
        (void)close(parent_fd);
    }
    free(path_copy);
    snag_permissions_free(&permissions);
    snag_secret_clear(output.data, output.len);
    snag_secret_clear(input.data, input.len);
    snag_buf_free(&output);
    snag_buf_free(&input);
    errno = saved;
    return rc;
}

int
snag_config_save_top(const char *path, const struct snag_top_settings *settings,
    char *error, size_t size)
{
    return save_config_settings(path, true, NULL, NULL, NULL, NULL, 0u, false, NULL,
        settings, error, size);
}

int
snag_config_save_model(const char *path, bool allow_create, const char *provider, const char *model,
    const char *effort, char *error, size_t error_size)
{
    return save_config_settings(
        path, allow_create, provider, model, effort, NULL, 0u, false, NULL, NULL,
        error, error_size);
}

int
snag_config_save_fallback(struct snag_config *config, const char *path, bool allow_create,
    const char *value, char *error, size_t error_size)
{
    if (!value || !snag_text_valid(value, 1u, sizeof(config->fallback_model) - 1u) ||
        strchr(value, '\n') || strchr(value, '\r'))
        return snag_fail(error, error_size, EINVAL, "invalid fallback model");
    if (save_config_settings(path, allow_create, config->provider, config->model,
            config->reasoning_effort, NULL, 0u, false, value, NULL, error, error_size) < 0)
        return -1;
    (void)snag_strcpy(config->fallback_model, sizeof(config->fallback_model), value);
    return 0;
}

static int
save_context_settings(struct snag_config *config, const char *path, bool allow_create,
    const char *provider, const char *model, const char *effort, uint64_t tokens,
    char *error, size_t error_size)
{
    if (!tokens)
        return snag_fail(error, error_size, EINVAL,
            "context window is unknown; use /context with an explicit token count");
    if (!config || !snag_config_name_valid(provider) ||
        tokens > SNAG_CONFIG_TOKEN_LIMIT_MAX || !model || !*model || strchr(model, '*') ||
        strchr(model, '?') || strchr(model, '[') || strchr(model, ']'))
        return snag_fail(error, error_size, EINVAL, "invalid context default");
    const struct snag_provider_config *selected = snag_config_provider(config, provider);
    if (!selected)
        return snag_fail(error, error_size, EINVAL, "context provider is not configured");
    size_t index = 0u;
    for (; index < config->model_limit_count; ++index) {
        if (!strcmp(config->model_limits[index].provider, provider) &&
            !strcmp(config->model_limits[index].model, model))
            break;
    }
    if (index == config->model_limit_count && grow_model_limits(config) < 0)
        return snag_errorf(error, error_size, "cannot allocate the context default");
    if (save_config_settings(path, allow_create, provider, model, effort ? effort : "default",
            selected, tokens, effort != NULL, NULL, NULL, error, error_size) < 0)
        return -1;
    struct snag_model_limit_config *limit = &config->model_limits[index];
    if (index == config->model_limit_count) {
        memset(limit, 0, sizeof(*limit));
        (void)snag_strcpy(limit->provider, sizeof(limit->provider), provider);
        (void)snag_strcpy(limit->model, sizeof(limit->model), model);
        ++config->model_limit_count;
    }
    limit->context_window_tokens = tokens;
    return 0;
}

int
snag_config_save_context(struct snag_config *config, const char *path, bool allow_create,
    const char *provider, const char *model, uint64_t tokens, char *error, size_t error_size)
{
    return save_context_settings(config, path, allow_create, provider, model, NULL, tokens,
        error, error_size);
}

int
snag_config_save_model_context(struct snag_config *config, const char *path, bool allow_create,
    const char *provider, const char *model, const char *effort, uint64_t tokens,
    char *error, size_t error_size)
{
    return save_context_settings(config, path, allow_create, provider, model, effort, tokens,
        error, error_size);
}

int
snag_config_save_provider(const char *path, bool allow_create,
    const struct snag_provider_config *provider, const char *initial_model, const char *effort,
    char *error, size_t error_size)
{
    if (!provider || !snag_config_name_valid(provider->name) ||
        ((snag_auth_uses_codex(provider->auth) && strcmp(provider->base_url, SNAG_CHATGPT_BASE)) ||
            (provider->auth == SNAG_AUTH_META && !snag_is_meta_base(provider->base_url))) ||
        strchr(provider->base_url, '\n') || strchr(provider->base_url, '\r'))
        return snag_errorf(error, error_size, "invalid provider settings");
    return save_config_settings(path, allow_create, provider->name,
        initial_model ? initial_model : "", effort ? effort : "default", provider,
        0u, false, NULL, NULL,
        error, error_size);
}

const struct snag_provider_config *
snag_config_provider(const struct snag_config *config, const char *name)
{
    if (!config || config->provider_count == 0u) return NULL;
    if (!name) return &config->providers[0];
    for (size_t i = 0; i < config->provider_count; ++i)
        if (strcmp(config->providers[i].name, name) == 0) return &config->providers[i];
    return NULL;
}

bool
snag_config_provider_is_openrouter(const struct snag_provider_config *provider)
{
    static const char host[] = "openrouter.ai";
    const char *url = provider ? provider->base_url : "";
    const char *suffix;

    if (strncmp(url, "https://", 8u) == 0)
        url += 8u;
    else if (strncmp(url, "http://", 7u) == 0)
        url += 7u;
    else
        return false;
    if (strncasecmp(url, host, sizeof(host) - 1u) != 0) return false;
    suffix = url + sizeof(host) - 1u;
    if (*suffix == '.') ++suffix;
    if (*suffix == ':') {
        unsigned int port = 0u;

        ++suffix;
        if (*suffix < '0' || *suffix > '9') return false;
        while (*suffix >= '0' && *suffix <= '9') {
            port = port * 10u + (unsigned int)(*suffix++ - '0');
            if (port > 65535u) return false;
        }
        if (!port) return false;
    }
    return *suffix == '\0' || *suffix == '/';
}

const char *
snag_config_model_upstream(const struct snag_provider_config *provider, const char *model)
{
    if (provider && model)
        for (size_t i = 0; i < provider->model_count; ++i)
            if (strcmp(provider->models[i].name, model) == 0) return provider->models[i].upstream;
    return model;
}

static bool
model_pattern_matches(const char *pattern, const char *name)
{
    const char *star = NULL, *retry = NULL;

    while (*name) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = name;
        } else if (*pattern == *name) {
            ++pattern;
            ++name;
        } else if (star) {
            pattern = star;
            name = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*') ++pattern;
    return !*pattern;
}

bool
snag_config_resolve_limits(const struct snag_config *config, const char *provider, const char *name,
    struct snag_model_limit_config *out, const struct snag_model_limit_config *sources[3])
{
    memset(out, 0, sizeof(*out));
    if (sources) memset(sources, 0, 3u * sizeof(*sources));
    for (unsigned int tier = 0u; tier < 3u; ++tier) {
        for (size_t i = 0; i < config->model_limit_count; ++i) {
            const struct snag_model_limit_config *rule = &config->model_limits[i];
            bool wildcard = strchr(rule->model, '*') != NULL;
            if (strcmp(rule->provider, provider) != 0) continue;
            if (tier == 0u ? rule->model[0] != '\0'
                           : (!rule->model[0] || wildcard != (tier == 1u) ||
                                 !model_pattern_matches(rule->model, name)))
                continue;
            if (rule->context_window_tokens) {
                out->context_window_tokens = rule->context_window_tokens;
                if (sources) sources[0] = rule;
            }
            if (rule->max_input_tokens) {
                out->max_input_tokens = rule->max_input_tokens;
                if (sources) sources[1] = rule;
            }
            if (rule->max_output_tokens) {
                out->max_output_tokens = rule->max_output_tokens;
                if (sources) sources[2] = rule;
            }
            if (rule->image_tokens) out->image_tokens = rule->image_tokens;
            if (rule->reasoning_efforts) out->reasoning_efforts = rule->reasoning_efforts;
#define MERGE_EXEC(field, bit)                                                                     \
    do {                                                                                           \
        if (rule->execution_present & (bit)) {                                                     \
            out->field = rule->field;                                                              \
            out->execution_present |= (bit);                                                       \
        }                                                                                          \
    } while (0)
            MERGE_EXEC(default_yield_ms, SNAG_MODEL_EXEC_DEFAULT_YIELD);
            MERGE_EXEC(max_wait_ms, SNAG_MODEL_EXEC_MAX_WAIT);
            MERGE_EXEC(max_parallel_commands, SNAG_MODEL_EXEC_MAX_PARALLEL);
            MERGE_EXEC(default_timeout_ms, SNAG_MODEL_EXEC_DEFAULT_TIMEOUT);
            MERGE_EXEC(max_timeout_ms, SNAG_MODEL_EXEC_MAX_TIMEOUT);
            MERGE_EXEC(tool_output_bytes, SNAG_MODEL_EXEC_TOOL_OUTPUT);
            MERGE_EXEC(tool_output_approx_tokens, SNAG_MODEL_EXEC_TOOL_OUTPUT);
            MERGE_EXEC(output_cache_bytes, SNAG_MODEL_EXEC_OUTPUT_CACHE);
#undef MERGE_EXEC
        }
    }
    /* Capacity presence only; reasoning_efforts, image_tokens and execution
     * settings merge independently of the capacity callers' source selection. */
    return out->context_window_tokens || out->max_input_tokens || out->max_output_tokens;
}

int
snag_config_resolve_execution(const struct snag_config *config, const char *provider,
    const char *model, struct snag_execution_config *out, char *error, size_t error_size)
{
    struct snag_model_limit_config resolved;

    if (!config || !provider || !model || !out) return snag_errno(EINVAL);
    *out = (struct snag_execution_config){config->default_yield_ms, config->max_wait_ms,
        config->max_parallel_commands, config->default_timeout_ms, config->max_timeout_ms,
        config->tool_output_bytes, config->output_cache_bytes,
        config->tool_output_approx_tokens, {0}};
    (void)snag_config_resolve_limits(config, provider, model, &resolved, NULL);
#define APPLY_EXEC(field, bit)                                                                     \
    do {                                                                                           \
        if (resolved.execution_present & (bit)) out->field = resolved.field;                       \
    } while (0)
    APPLY_EXEC(default_yield_ms, SNAG_MODEL_EXEC_DEFAULT_YIELD);
    APPLY_EXEC(max_wait_ms, SNAG_MODEL_EXEC_MAX_WAIT);
    APPLY_EXEC(max_parallel_commands, SNAG_MODEL_EXEC_MAX_PARALLEL);
    APPLY_EXEC(default_timeout_ms, SNAG_MODEL_EXEC_DEFAULT_TIMEOUT);
    APPLY_EXEC(max_timeout_ms, SNAG_MODEL_EXEC_MAX_TIMEOUT);
    APPLY_EXEC(tool_output_bytes, SNAG_MODEL_EXEC_TOOL_OUTPUT);
    APPLY_EXEC(tool_output_approx_tokens, SNAG_MODEL_EXEC_TOOL_OUTPUT);
    APPLY_EXEC(output_cache_bytes, SNAG_MODEL_EXEC_OUTPUT_CACHE);
#undef APPLY_EXEC
    if (out->default_yield_ms > out->max_wait_ms)
        return snag_fail(error, error_size, EINVAL,
            "effective default_yield_ms exceeds max_wait_ms for %s/%s", provider, model);
    if (out->default_timeout_ms > out->max_timeout_ms)
        return snag_fail(error, error_size, EINVAL,
            "effective default_timeout_ms exceeds max_timeout_ms for %s/%s", provider, model);
    return 0;
}

void
snag_execution_calibrate(struct snag_execution_config *execution,
    struct snag_token_calibration calibration)
{
    execution->token_calibration = calibration;
    if (execution->tool_output_approx_tokens) {
        uint64_t bytes = snag_token_bytes(execution->tool_output_approx_tokens, calibration);
        execution->tool_output_bytes = bytes > SNAG_CONFIG_TOKEN_LIMIT_MAX
                                          ? SNAG_CONFIG_TOKEN_LIMIT_MAX : (uint32_t)bytes;
    }
}
