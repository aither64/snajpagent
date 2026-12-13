/* SPDX-License-Identifier: GPL-2.0-only */
#include "turn.h"
#include "media.h"
#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *
snag_prompt_parse(const char *text, bool *read_only)
{
    *read_only = strncmp(text, "/ro", 3u) == 0 && (!text[3] || isspace((unsigned char)text[3]));
    if (*read_only) {
        text += 3u;
        while (isspace((unsigned char)*text)) ++text;
    } else if (text[0] == '/' && text[1] == '/') {
        ++text;
    }
    return text;
}

bool
snag_prompt_command(const char *text)
{
    bool read_only;
    if (!text) return false;
    while (isspace((unsigned char)*text)) ++text;
    if (text[0] != '/' || text[1] == '/' || strchr(text, '\n')) return false;
    (void)snag_prompt_parse(text, &read_only);
    return !read_only || snag_command_chained(text, strlen(text));
}

static bool
mcp_name(const char *name, char policy)
{
    return name && strlen(name) == 62u && !strncmp(name, "mcp_", 4u) &&
        name[4] == policy && name[5] == '_' && snag_hex_is_lower(name + 6u, 56u);
}

json_t *
snag_response_arguments_store(const char *name, json_t *arguments)
{
    if (!mcp_name(name, 'r') && !mcp_name(name, 'w')) return arguments;
    struct snag_buf wire = {.max = SNAG_MAX_TOOL_ARGUMENTS};
    json_t *stored = NULL;
    if (snag_json_diagnostic(arguments, &wire) == 0 && snag_buf_terminate(&wire) == 0)
        stored = json_pack("{s:s}", "mcp_arguments_json", (char *)wire.data);
    json_decref(arguments);
    snag_buf_free(&wire);
    return stored;
}

json_t *
snag_response_arguments(const struct snag_response_item *call)
{
    if ((mcp_name(call->name, 'r') || mcp_name(call->name, 'w')) &&
        snag_json_exact_keys(call->arguments, "mcp_arguments_json")) {
        const char *wire = snag_json_string(call->arguments, "mcp_arguments_json");
        json_t *value = wire ? snag_json_load_strict((const unsigned char *)wire, strlen(wire),
            SNAG_MAX_TOOL_ARGUMENTS, NULL, 0u) : NULL;
        if (json_is_object(value)) return value;
        json_decref(value);
        return NULL;
    }
    return call->arguments ? json_incref(call->arguments) : json_object();
}

bool
snag_read_only_tool(const char *name)
{
    if (mcp_name(name, 'r')) return true;
    return snag_string_in(name,
        "get_cwd list_files read_file grep view_image view_video read_document "
        "listen_audio transcribe_audio read_tool_output read_session_history "
        "list_goals download_queue skills work_context running_commands");
}

const char *
snag_item_kind_name(enum snag_item_kind kind)
{
    switch (kind) {
    case SNAG_ITEM_ASSISTANT:
        return "assistant";
    case SNAG_ITEM_REFUSAL:
        return "refusal";
    case SNAG_ITEM_TOOL_CALL:
        return "tool_call";
    }
    return NULL;
}

uint64_t
snag_capacity_safety_ceiling(uint64_t context_limit_tokens, uint64_t requested_input_tokens,
    uint64_t requested_output_tokens)
{
    uint64_t ceiling = 0u;

    if (context_limit_tokens)
        ceiling = context_limit_tokens > requested_output_tokens
                      ? context_limit_tokens - requested_output_tokens
                      : 1u;
    if (requested_input_tokens > 1u && (!ceiling || requested_input_tokens - 1u < ceiling))
        ceiling = requested_input_tokens - 1u;
    return ceiling;
}

const char *
snag_item_phase_name(enum snag_item_phase phase)
{
    switch (phase) {
    case SNAG_PHASE_COMMENTARY:
        return "commentary";
    case SNAG_PHASE_FINAL_ANSWER:
        return "final_answer";
    case SNAG_PHASE_NONE:
        break;
    }
    return NULL;
}

bool
snag_provider_id_valid(const char *s)
{
    if (!snag_text_valid(s, 1u, SNAG_MAX_PROVIDER_ID)) return false;
    size_t len = strlen(s);
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7fu ||
            (c == 0xc2u && i + 1u < len && (unsigned char)s[i + 1u] >= 0x80u &&
                (unsigned char)s[i + 1u] <= 0x9fu))
            return false;
    }
    return true;
}

static bool
public_kind(enum snag_item_kind kind)
{
    return kind == SNAG_ITEM_ASSISTANT || kind == SNAG_ITEM_REFUSAL;
}

struct snag_response_item
snag_response_graph_item(const struct snag_response_graph *graph, size_t index)
{
    json_t *value = json_array_get(graph->items, index);
    const char *kind = snag_json_string(value, "kind");
    const char *phase = snag_json_string(value, "phase");
    const char *local = snag_json_string(value, "local_item_id");
    const char *call = snag_json_string(value, "call_id");
    return (struct snag_response_item){
        .kind = kind && !strcmp(kind, "assistant") ? SNAG_ITEM_ASSISTANT
                : kind && !strcmp(kind, "refusal") ? SNAG_ITEM_REFUSAL
                                                   : SNAG_ITEM_TOOL_CALL,
        .phase = phase && !strcmp(phase, "commentary")     ? SNAG_PHASE_COMMENTARY
                 : phase && !strcmp(phase, "final_answer") ? SNAG_PHASE_FINAL_ANSWER
                                                           : SNAG_PHASE_NONE,
        .local_item_id = local && snag_hex_is_lower(local, SNAG_ID_HEX_LEN) ? local : "",
        .call_id = call && snag_hex_is_lower(call, SNAG_ID_HEX_LEN) ? call : "",
        .provider_item_id = (char *)snag_json_string(value, "provider_item_id"),
        .provider_call_id = (char *)snag_json_string(value, "provider_call_id"),
        .name = (char *)snag_json_string(value, "name"),
        .text = (char *)snag_json_string(value, "text"),
        .arguments = json_object_get(value, "arguments")};
}

int
snag_response_usage_valid(const struct snag_response_usage *usage)
{
    uint64_t sum;

    if (!usage) return snag_errno(EINVAL);
    if ((usage->input_known && usage->input_tokens > (uint64_t)LLONG_MAX) ||
        (usage->output_known && usage->output_tokens > (uint64_t)LLONG_MAX) ||
        (usage->reasoning_known && usage->reasoning_tokens > (uint64_t)LLONG_MAX) ||
        (usage->total_known && usage->total_tokens > (uint64_t)LLONG_MAX))
        return snag_errno(EOVERFLOW);
    if (usage->reasoning_known && usage->output_known &&
        usage->reasoning_tokens > usage->output_tokens)
        return snag_errno(EINVAL);
    if (usage->input_known && usage->output_known && usage->total_known) {
        if (usage->input_tokens > UINT64_MAX - usage->output_tokens) return snag_errno(EOVERFLOW);
        sum = usage->input_tokens + usage->output_tokens;
        if (usage->total_tokens != sum) return snag_errno(EINVAL);
    }
    return 0;
}

uint64_t
snag_response_usage_output_floor(const struct snag_response_usage *usage)
{
    if (usage->output_known) return usage->output_tokens;
    return usage->reasoning_known ? usage->reasoning_tokens : 0u;
}

json_t *
snag_response_usage_json(const struct snag_response_usage *usage)
{
    if (snag_response_usage_valid(usage) < 0) return NULL;
    return usage->cached_known
               ? json_pack("{s:o,s:o,s:o,s:o,s:o}", "input_tokens",
                     usage->input_known ? json_integer((json_int_t)usage->input_tokens)
                                        : json_null(),
                     "output_tokens",
                     usage->output_known ? json_integer((json_int_t)usage->output_tokens)
                                         : json_null(),
                     "reasoning_tokens",
                     usage->reasoning_known ? json_integer((json_int_t)usage->reasoning_tokens)
                                            : json_null(),
                     "total_tokens",
                     usage->total_known ? json_integer((json_int_t)usage->total_tokens)
                                        : json_null(),
                     "cached_tokens", json_integer((json_int_t)usage->cached_input_tokens))
               : json_pack("{s:o,s:o,s:o,s:o}", "input_tokens",
                     usage->input_known ? json_integer((json_int_t)usage->input_tokens)
                                        : json_null(),
                     "output_tokens",
                     usage->output_known ? json_integer((json_int_t)usage->output_tokens)
                                         : json_null(),
                     "reasoning_tokens",
                     usage->reasoning_known ? json_integer((json_int_t)usage->reasoning_tokens)
                                            : json_null(),
                     "total_tokens",
                     usage->total_known ? json_integer((json_int_t)usage->total_tokens)
                                        : json_null());
}

int
snag_response_usage_from_json(const json_t *value, struct snag_response_usage *usage)
{
    struct snag_response_usage parsed;

    memset(&parsed, 0, sizeof(parsed));
    /* Journals written before cache accounting carry the four-key form; accept both. */
    if (!usage ||
        (!snag_json_exact_keys(value, "input_tokens output_tokens reasoning_tokens total_tokens") &&
            !snag_json_exact_keys(value, "input_tokens output_tokens reasoning_tokens total_tokens "
                                         "cached_tokens")) ||
        snag_json_optional_u64(
            value, "cached_tokens", &parsed.cached_input_tokens, &parsed.cached_known) < 0 ||
        snag_json_optional_u64(value, "input_tokens", &parsed.input_tokens, &parsed.input_known) <
            0 ||
        snag_json_optional_u64(
            value, "output_tokens", &parsed.output_tokens, &parsed.output_known) < 0 ||
        snag_json_optional_u64(
            value, "reasoning_tokens", &parsed.reasoning_tokens, &parsed.reasoning_known) < 0 ||
        snag_json_optional_u64(value, "total_tokens", &parsed.total_tokens, &parsed.total_known) <
            0 ||
        snag_response_usage_valid(&parsed) < 0)
        return snag_errno(EINVAL);
    *usage = parsed;
    return 0;
}

void
snag_response_graph_free(struct snag_response_graph *graph)
{
    json_decref(graph->items);
    json_decref(graph->continuation);
    free(graph->provider_response_id);
    *graph = (struct snag_response_graph){0};
}

bool
snag_reasoning_item_valid(const json_t *item)
{
    const char *type = snag_json_string(item, "type");
    const char *status = snag_json_string(item, "status");
    if (!type || strcmp(type, "reasoning") != 0 ||
        (json_object_get(item, "id") &&
            !snag_text_valid(snag_json_string(item, "id"), 1u, SNAG_MAX_PROVIDER_ID)) ||
        (json_object_get(item, "status") && !json_is_null(json_object_get(item, "status")) &&
            (!status || strcmp(status, "completed") != 0)) ||
        (json_object_get(item, "encrypted_content") &&
            !json_is_null(json_object_get(item, "encrypted_content")) &&
            !snag_text_valid(
                snag_json_string(item, "encrypted_content"), 0u, SNAG_MAX_RESPONSE_GRAPH)))
        return false;
    /* Preserve bounded provider extensions as opaque continuation, never as
     * graph actions. Only the fields consumed by this protocol need decoding. */
    const char *fields[] = {"content", "summary"};
    const char *types[] = {"reasoning_text", "summary_text"};
    for (size_t f = 0; f < 2u; ++f) {
        const json_t *parts = json_object_get(item, fields[f]);
        if (!parts || json_is_null(parts)) continue;
        if (!json_is_array(parts)) return false;
        for (size_t i = 0; i < json_array_size(parts); ++i) {
            const json_t *part = json_array_get(parts, i);
            const char *kind = snag_json_string(part, "type");
            if (!json_is_object(part) || !kind || strcmp(kind, types[f]) != 0 ||
                !snag_text_valid(snag_json_string(part, "text"), 0u, SNAG_MAX_RESPONSE_GRAPH))
                return false;
        }
    }
    return snag_json_digest_bounded(item, SNAG_MAX_RESPONSE_GRAPH, NULL, NULL) == 0;
}

bool
snag_response_continuation_valid(const json_t *items, size_t semantic_count)
{
    size_t previous = 0u;
    if (!json_is_array(items) ||
        snag_json_digest_bounded(items, SNAG_MAX_RESPONSE_GRAPH, NULL, NULL) < 0)
        return false;
    for (size_t i = 0; i < json_array_size(items); ++i) {
        const json_t *record = json_array_get(items, i);
        json_t *index = json_object_get(record, "before");
        if (!snag_json_exact_keys(record, "before item") || !json_is_integer(index) ||
            json_integer_value(index) < 0 || (uint64_t)json_integer_value(index) > semantic_count ||
            (uint64_t)json_integer_value(index) < previous ||
            !snag_reasoning_item_valid(json_object_get(record, "item")))
            return false;
        previous = (size_t)json_integer_value(index);
    }
    return true;
}

int
snag_response_graph_set_provider_id(
    struct snag_response_graph *graph, const char *provider_response_id)
{
    char *copy;
    if (!snag_provider_id_valid(provider_response_id)) return snag_errno(EINVAL);
    copy = snag_strdup_checked(provider_response_id, SNAG_MAX_PROVIDER_ID);
    if (!copy) return -1;
    free(graph->provider_response_id);
    graph->provider_response_id = copy;
    return 0;
}

bool
snag_host_tool_name_valid(const char *name)
{
    static const char alphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    return name && *name && strlen(name) <= SNAG_HOST_TOOL_NAME_MAX &&
        strspn(name, alphabet) == strlen(name);
}

bool
snag_tool_name_valid(const char *name)
{
    return (name && !strncmp(name, SNAG_HOST_TOOL_PREFIX, sizeof(SNAG_HOST_TOOL_PREFIX) - 1u) &&
               snag_host_tool_name_valid(name + sizeof(SNAG_HOST_TOOL_PREFIX) - 1u)) ||
           mcp_name(name, 'w') || snag_read_only_tool(name) ||
           snag_string_in(name,
               "exec_command write_stdin speak_text apply_patch write_file edit_file cd "
               "select_model send_file inspect_session read_voice_history read_working_history "
               "submit_input interrupt_turn "
               "set_voice_mode voice_output ui_input "
               "create_goal update_goal irc_send irc_state "
               "irc_topic irc_nick irc_connect irc_host irc_disconnect irc_sleep irc_compact "
               "timer defer_steering set_command_shell");
}

static bool
arguments_bounded(const json_t *arguments)
{
    return json_is_object(arguments) &&
           snag_json_digest_bounded(arguments, SNAG_MAX_TOOL_ARGUMENTS, NULL, NULL) == 0;
}

static bool
item_valid(const json_t *value)
{
    const char *kind = snag_json_string(value, "kind");
    const char *phase = snag_json_string(value, "phase");
    const char *id =
        snag_json_string(value, kind && !strcmp(kind, "tool_call") ? "call_id" : "local_item_id");

    if (!kind || !id || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
        !snag_provider_id_valid(snag_json_string(value, "provider_item_id")))
        return false;
    if (!strcmp(kind, "tool_call"))
        return snag_json_exact_keys(
                   value, "arguments call_id kind name provider_call_id provider_item_id") &&
               snag_provider_id_valid(snag_json_string(value, "provider_call_id")) &&
               snag_tool_name_valid(snag_json_string(value, "name")) &&
               arguments_bounded(json_object_get(value, "arguments"));
    return snag_string_in(kind, "assistant refusal") &&
           snag_json_exact_keys(value, "kind local_item_id phase provider_item_id text") && phase &&
           (!strcmp(phase, "final_answer") ||
               (!strcmp(kind, "assistant") && !strcmp(phase, "commentary"))) &&
           snag_text_valid(snag_json_string(value, "text"), 1u, SNAG_MAX_PUBLIC_ITEM);
}

/* Takes ownership. Admission never leaves a partially appended item. */
static int
append_item(struct snag_response_graph *graph, json_t *value)
{
    size_t bytes, total;
    int rc = -1;

    if (!value) return -1;
    if (!item_valid(value)) {
        errno = EINVAL;
        goto out;
    }
    if (snag_json_digest_bounded(value, SNAG_MAX_RESPONSE_GRAPH, NULL, &bytes) < 0 ||
        !snag_size_add(bytes, graph->count ? 1u : 2u, &total) ||
        (graph->count && !snag_size_add(graph->encoded_bytes, total, &total)) ||
        total > SNAG_MAX_RESPONSE_GRAPH) {
        errno = EOVERFLOW;
        goto out;
    }
    if (!graph->items && !(graph->items = json_array())) goto out;
    if (json_array_append(graph->items, value) < 0) goto out;
    ++graph->count;
    graph->encoded_bytes = total;
    rc = 0;
out:
    json_decref(value);
    return rc;
}

int
snag_response_graph_add_public(struct snag_response_graph *graph, enum snag_item_kind kind,
    enum snag_item_phase phase, const char *provider_item_id, const char *text)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    if (!public_kind(kind) ||
        (phase != SNAG_PHASE_FINAL_ANSWER &&
            (kind != SNAG_ITEM_ASSISTANT || phase != SNAG_PHASE_COMMENTARY)) ||
        !snag_provider_id_valid(provider_item_id) ||
        !snag_text_valid(text, 1u, SNAG_MAX_PUBLIC_ITEM))
        return snag_errno(EINVAL);
    if (snag_random_id(id) < 0) return -1;
    return append_item(graph, json_pack("{s:s,s:s,s:s,s:s,s:s}", "kind", snag_item_kind_name(kind),
                                  "local_item_id", id, "phase", snag_item_phase_name(phase),
                                  "provider_item_id", provider_item_id, "text", text));
}

int
snag_response_graph_add_call(struct snag_response_graph *graph, const char *provider_item_id,
    const char *provider_call_id, const char *name, json_t *arguments)
{
    char id[SNAG_ID_HEX_LEN + 1u];
    json_t *value;
    if (!snag_provider_id_valid(provider_item_id) || !snag_provider_id_valid(provider_call_id) ||
        !snag_tool_name_valid(name) || !arguments_bounded(arguments)) {
        json_decref(arguments);
        return snag_errno(EINVAL);
    }
    if (snag_random_id(id) < 0) {
        json_decref(arguments);
        return -1;
    }
    value = json_pack("{s:s,s:s,s:s,s:s,s:s,s:O}", "kind", "tool_call", "call_id", id,
        "provider_item_id", provider_item_id, "provider_call_id", provider_call_id, "name", name,
        "arguments", arguments);
    json_decref(arguments);
    return append_item(graph, value);
}

static int
identifiers_valid(const struct snag_response_graph *graph, char *error, size_t error_size)
{
    for (size_t i = 0; i < graph->count; ++i) {
        struct snag_response_item item = snag_response_graph_item(graph, i);
        bool public = public_kind(item.kind);
        const char *id = public ? item.local_item_id : item.call_id;

        if (!snag_hex_is_lower(id, SNAG_ID_HEX_LEN))
            return snag_fail(error, error_size, EINVAL, "response item %zu has an invalid %s id", i,
                public ? "local" : "call");
        for (size_t j = 0; j < i; ++j) {
            struct snag_response_item previous = snag_response_graph_item(graph, j);
            if (public == public_kind(previous.kind) &&
                !strcmp(id, public ? previous.local_item_id : previous.call_id))
                return snag_fail(error, error_size, EINVAL, "response graph repeats a %s id",
                    public ? "local item" : "call");
        }
    }
    return 0;
}

int
snag_response_graph_classify(const struct snag_response_graph *graph,
    struct snag_graph_decision *decision, char *error, size_t error_size)
{
    size_t terminal_count = 0;
    size_t terminal_index = 0;
    size_t last_speech = 0;
    size_t calls = 0;
    size_t bad_index = 0;

    memset(decision, 0, sizeof(*decision));
    if (!snag_provider_id_valid(graph->provider_response_id))
        return snag_fail(error, error_size, EINVAL, "response graph has no valid response id");
    if (identifiers_valid(graph, error, error_size) < 0) return -1;
    for (size_t i = 0; i < graph->count; ++i) {
        struct snag_response_item view = snag_response_graph_item(graph, i);
        const struct snag_response_item *item = &view;
        bad_index = i;
        if (!snag_provider_id_valid(item->provider_item_id)) {
            return snag_fail(
                error, error_size, EINVAL, "response item %zu has invalid identity", i);
        }
        if (!item_valid(json_array_get(graph->items, i))) goto bad_item;
        if (public_kind(item->kind)) {
            last_speech = i;
            if (item->phase == SNAG_PHASE_FINAL_ANSWER) {
                ++terminal_count;
                terminal_index = i;
            }
        } else {
            ++calls;
        }
    }
    {
        json_t *items = graph->items ? json_incref(graph->items) : json_array();
        int rc = items ? snag_json_digest_bounded(items, SNAG_MAX_RESPONSE_GRAPH, NULL, NULL) : -1;
        json_decref(items);
        if (rc < 0) return snag_fail(error, error_size, EOVERFLOW, "response graph exceeds 8 MiB");
    }
    decision->call_count = calls;
    if (terminal_count > 1u || (terminal_count && calls) ||
        (terminal_count && terminal_index != last_speech)) {
        decision->outcome = SNAG_GRAPH_CONFLICT;
        decision->message = terminal_count > 1u
                                ? "provider response contained multiple terminal answers"
                            : calls ? "provider response combined a terminal answer with tool calls"
                                    : "terminal answer was not the last assistant or refusal item";
        return 0;
    }
    if (terminal_count == 1u) {
        decision->final_index = terminal_index;
        decision->outcome =
            snag_response_graph_item(graph, terminal_index).kind == SNAG_ITEM_REFUSAL
                ? SNAG_GRAPH_REFUSAL
                : SNAG_GRAPH_FINAL;
        return 0;
    }
    if (calls) {
        decision->outcome = SNAG_GRAPH_CALLS;
        return 0;
    }
    decision->outcome = SNAG_GRAPH_NONPRODUCTIVE;
    decision->message = "provider completed without a final answer, refusal, or tool call";
    return 0;

bad_item:
    return snag_fail(
        error, error_size, EINVAL, "response item %zu has an invalid shape", bad_index);
}

int
snag_tool_action_digest(const struct snag_response_item *call, const char *resolved_workdir,
    char out[SNAG_SHA256_HEX_LEN + 1u])
{
    json_t *action;
    int rc;

    if (!call || call->kind != SNAG_ITEM_TOOL_CALL || !resolved_workdir) return -1;
    action = json_pack("{s:O,s:s,s:s}", "arguments", call->arguments, "name", call->name,
        "resolved_workdir", resolved_workdir);
    if (!action) return -1;
    rc = snag_json_digest(action, out);
    json_decref(action);
    return rc;
}

json_t *
snag_response_graph_json(const struct snag_response_graph *graph)
{
    return graph->items ? json_deep_copy(graph->items) : json_array();
}

int
snag_response_graph_from_json(
    struct snag_response_graph *graph, const json_t *items, char *error, size_t error_size)
{
    if (!json_is_array(items))
        return snag_fail(error, error_size, EINVAL, "invalid response item array");
    for (size_t i = 0u; i < json_array_size(items); ++i)
        if (append_item(graph, json_deep_copy(json_array_get(items, i))) < 0)
            return snag_fail(
                error, error_size, EINVAL, "invalid response item at index %zu", graph->count);
    return identifiers_valid(graph, error, error_size);
}

int
snag_partial_public_validate(const json_t *items, char *error, size_t error_size)
{
    int rc = -1;

    struct snag_response_graph graph = {0};
    if (snag_response_graph_from_json(&graph, items, error, error_size) < 0) goto out;
    for (size_t i = 0; i < graph.count; ++i) {
        if (!public_kind(snag_response_graph_item(&graph, i).kind)) {
            (void)snag_fail(
                error, error_size, EINVAL, "partial public array contains a non-public item");
            goto out;
        }
    }
    rc = 0;
out:
    snag_response_graph_free(&graph);
    return rc;
}

json_t *
snag_tool_result(const char *status, const char *reason, const char *model_text, int exit_code,
    uint64_t duration_ms)
{
    json_t *out = json_pack("{s:I,s:n,s:n,s:s,s:s?,s:n,s:s,"
                            "s:{s:i,s:s,s:i,s:s,s:i},s:{s:i,s:s,s:i,s:s,s:i}}",
        "duration_ms", (json_int_t)duration_ms, "exit_code", "handle", "model_text", model_text,
        "reason", reason, "signal", "status", status, "stderr", "discarded_bytes", 0, "encoding",
        "utf8", "original_bytes", 0, "retained", "", "retained_bytes", 0, "stdout",
        "discarded_bytes", 0, "encoding", "utf8", "original_bytes", 0, "retained", "",
        "retained_bytes", 0);

    if (out && exit_code >= 0 && snag_json_set_new(out, "exit_code", json_integer(exit_code)) < 0) {
        json_decref(out);
        return NULL;
    }
    return out;
}

json_t *
snag_tool_result_not_run(const char *reason)
{
    const char *help =
        "Review the declared tool schema and current session state before proposing another call.";
    if (!strcmp(reason, "process_limit"))
        help = "All managed process slots are occupied. Collect ready results or finish an "
               "existing handle before starting another command.";
    else if (!strcmp(reason, "process_busy"))
        help = "This handle already has an invocation in progress. Use at most one write_stdin per "
               "handle per response; collect it after the current invocation returns.";
    else if (!strcmp(reason, "stdin_busy"))
        help = "Previously accepted input is still pending. Do not resend it; wait with "
               "write_stdin data=\"\" or do independent work.";
    else if (!strcmp(reason, "stdin_closed"))
        help = "This process's input is already closed and cannot be reopened. Use write_stdin "
               "data=\"\" to collect output without sending more input.";
    else if (!strcmp(reason, "managed_process_handle_mismatch"))
        help = "No live process matches this handle. Use an exact handle from current unsettled "
               "process state; terminal or previous-process handles cannot be reused.";
    else if (snag_string_in(reason, "managed_process_conflict process_interaction_required"))
        help = "Inspect the current unsettled commands and use their write_stdin handles; do not "
               "restart a command merely to wait for it.";
    else if (!strcmp(reason, "invalid_arguments"))
        help =
            "Correct field names, types and ranges using the current tool schema. Supply required "
            "fields; nullable defaults use JSON null. Do not repeat unchanged invalid arguments.";
    else if (!strcmp(reason, "read_only"))
        help = "This turn permits only its declared read-only tools; use list_files, read_file or "
               "grep for local inspection.";
    else if (!strcmp(reason, "rule_rejected"))
        help = "A configured rule denied this call. Follow the stated policy or choose an allowed "
               "action.";
    else if (!strcmp(reason, "goal_budget"))
        help = "Summarize the work already done. The goal has no available budget for tools.";
    else if (!strcmp(reason, "recovery_unstarted"))
        help = "The previous agent process ended before this proposal started. Inspect current "
               "state before deciding whether to repeat the work.";
    else if (snag_string_in(
                 reason, "batch_yield operator_yield superseded_by_steering turn_cancelled"))
        help = "This proposal was skipped. Reassess current operator instructions and retained "
               "running handles before further work; started commands remain separate.";
    char text[768];
    (void)snprintf(text, sizeof(text), "Tool was not run: %s. %s", reason, help);
    return snag_tool_result("not_run", reason, text, -1, 0u);
}

json_t *
snag_tool_result_terminal(bool succeeded, const char *model_text)
{
    return snag_tool_result(
        succeeded ? "succeeded" : "failed", NULL, model_text, succeeded ? 0 : 1, 0u);
}

json_t *
snag_tool_result_outcome_unknown(const char *reason)
{
    char text[192];
    (void)snprintf(text, sizeof(text), "Tool outcome is unknown: %s", reason);
    return snag_tool_result("outcome_unknown", reason, text, -1, 0u);
}

static int
tool_excerpt_valid(const json_t *excerpt)
{
    const char *encoding;
    const char *retained;
    uint64_t discarded;
    uint64_t original;
    uint64_t retained_bytes;

    if (!snag_json_exact_keys(
            (json_t *)excerpt, "discarded_bytes encoding original_bytes retained retained_bytes") ||
        !(encoding = snag_json_string(excerpt, "encoding")) ||
        !(retained = snag_json_string(excerpt, "retained")) ||
        snag_json_integer_u64(excerpt, "discarded_bytes", &discarded) < 0 ||
        snag_json_integer_u64(excerpt, "original_bytes", &original) < 0 ||
        snag_json_integer_u64(excerpt, "retained_bytes", &retained_bytes) < 0)
        return -1;
    if (!snag_string_in(encoding, "utf8 base64")) return -1;
    if (strcmp(encoding, "utf8") == 0 && strlen(retained) != retained_bytes) return -1;
    if (strcmp(encoding, "base64") == 0 && strlen(retained) % 4u != 0) return -1;
    return original >= discarded ? 0 : -1;
}

static bool
reason_is_not_run(const char *reason)
{
    return snag_string_in(reason,
        "protocol_conflict read_only process_limit batch_yield operator_yield process_busy "
        "stdin_busy "
        "stdin_closed invalid_arguments managed_process_conflict "
        "managed_process_handle_mismatch recovery_unstarted superseded_by_steering "
        "turn_cancelled process_interaction_required rule_rejected goal_budget "
        "mcp_tool_not_in_turn_catalog mcp_approval_required "
        "mcp_invalid_header_arguments mcp_transport");
}

int
snag_tool_result_valid(const json_t *result)
{
    /* Optional fields extend the same required set, in dependency order. */
    const char *keys = "output_ref max_output_tokens duration_ms exit_code handle "
                       "model_text reason signal status stderr stdout";
    char content_keys[256];
    const char *status;
    const char *reason;
    const char *model_text;
    uint64_t duration;
    json_t *reason_value;
    json_t *handle;
    json_t *exit_value;
    json_t *signal_value;
    json_t *limit_value;

    if (!json_object_get(result, "output_ref"))
        keys += json_object_get(result, "max_output_tokens")
                    ? sizeof("output_ref")
                    : sizeof("output_ref max_output_tokens");
    json_t *content = json_object_get(result, "content");
    if (content) {
        if (!snag_media_content_valid(content)) return -1;
        snprintf(content_keys, sizeof(content_keys), "content %s", keys);
        keys = content_keys;
    }
    if (!snag_json_exact_keys(result, keys) ||
        snag_json_integer_u64(result, "duration_ms", &duration) < 0 ||
        !(status = snag_json_string(result, "status")) ||
        !(model_text = snag_json_string(result, "model_text")) ||
        tool_excerpt_valid(json_object_get(result, "stdout")) < 0 ||
        tool_excerpt_valid(json_object_get(result, "stderr")) < 0)
        return -1;
    limit_value = json_object_get(result, "max_output_tokens");
    if (limit_value && (!json_is_integer(limit_value) || json_integer_value(limit_value) < 1 ||
                           (uint64_t)json_integer_value(limit_value) > SNAG_CONFIG_TOKEN_LIMIT_MAX))
        return -1;
    json_t *ref = json_object_get(result, "output_ref");
    if (ref) {
        const char *h = snag_json_string(ref, "handle");
        const char *const begin[] = {"stdout_start", "stderr_start"};
        const char *const end[] = {"stdout_end", "stderr_end"};
        const char *const streams[] = {"stdout", "stderr"};
        uint64_t accepted, written, pending, log_start, log_end;
        if (!snag_json_exact_keys(ref, "handle stdout_start stdout_end stderr_start stderr_end "
                                       "stdin_accepted stdin_written "
                                       "stdin_pending stdin_open log_start log_end") ||
            !h || !snag_hex_is_lower(h, SNAG_ID_HEX_LEN) ||
            snag_json_integer_u64(ref, "log_start", &log_start) < 0 ||
            snag_json_integer_u64(ref, "log_end", &log_end) < 0 || log_start > log_end ||
            !json_is_boolean(json_object_get(ref, "stdin_open")) ||
            snag_json_integer_u64(ref, "stdin_accepted", &accepted) < 0 ||
            snag_json_integer_u64(ref, "stdin_written", &written) < 0 ||
            snag_json_integer_u64(ref, "stdin_pending", &pending) < 0 || written > accepted ||
            pending > accepted - written)
            return -1;
        for (unsigned int s = 0u; s < 2u; ++s) {
            uint64_t from, to, bytes;
            if (snag_json_integer_u64(ref, begin[s], &from) < 0 ||
                snag_json_integer_u64(ref, end[s], &to) < 0 || from > to ||
                snag_json_integer_u64(
                    json_object_get(result, streams[s]), "original_bytes", &bytes) < 0 ||
                bytes != to - from)
                return -1;
        }
    }
    (void)model_text;
    reason_value = json_object_get(result, "reason");
    handle = json_object_get(result, "handle");
    exit_value = json_object_get(result, "exit_code");
    signal_value = json_object_get(result, "signal");
    reason = snag_json_string(result, "reason");
    if (strcmp(status, "not_run") == 0)
        return reason_is_not_run(reason) && json_is_null(handle) ? 0 : -1;
    if (strcmp(status, "outcome_unknown") == 0)
        return reason && snag_string_in(reason,
                             "owner_lost unreaped_after_sigkill mcp_outcome_unknown") &&
                       json_is_null(handle)
                   ? 0
                   : -1;
    if (strcmp(status, "denied") == 0)
        return reason && strcmp(reason, "user_denied") == 0 && json_is_null(handle) ? 0 : -1;
    if (strcmp(status, "cancelled") == 0)
        return reason && strcmp(reason, "turn_cancelled") == 0 && json_is_null(handle) ? 0 : -1;
    if (strcmp(status, "running") == 0)
        return json_is_string(handle) &&
                       snag_hex_is_lower(json_string_value(handle), SNAG_ID_HEX_LEN) &&
                       (json_is_null(reason_value) ||
                           snag_string_in(reason, "timeout_handoff wait_timeout operator_yield "
                                                  "batch_yield steering_handoff"))
                   ? 0
                   : -1;
    if (!json_is_null(handle) ||
        (!json_is_null(reason_value) && !(reason && strcmp(reason, "output_drain_timeout") == 0 &&
                                            snag_string_in(status, "succeeded failed signaled"))))
        return -1;
    if (snag_string_in(status, "succeeded failed"))
        return json_is_integer(exit_value) && json_is_null(signal_value) ? 0 : -1;
    if (strcmp(status, "signaled") == 0)
        return json_is_null(exit_value) && json_is_integer(signal_value) ? 0 : -1;
    if (snag_string_in(status, "timed_out patch_rejected io_failed")) return 0;
    return -1;
}

bool
snag_pinned_commands_valid(const json_t *jobs)
{
    if (!json_is_array(jobs)) return false;
    for (size_t i = 0u; i < json_array_size(jobs); ++i) {
        const json_t *job = json_array_get(jobs, i);
        if (!snag_json_exact_keys(job, "id name command workdir shell on_resume enabled") ||
            !json_is_boolean(json_object_get(job, "enabled"))) return false;
        const char *keys[] = {"id", "name", "command", "workdir", "shell", "on_resume"};
        const size_t limits[] = {32u, 128u, 262144u, 4096u, 4096u, 262144u};
        for (size_t k = 0u; k < sizeof(keys) / sizeof(keys[0]); ++k) {
            const json_t *value = json_object_get(job, keys[k]);
            const char *text = json_string_value(value);
            if (!text || strlen(text) != json_string_length(value) ||
                strlen(text) > limits[k] || (!*text && k != 5u)) return false;
        }
        const char *id = snag_json_string(job, "id");
        const char *name = snag_json_string(job, "name");
        for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
            if (*p < 32u || *p == 127u) return false;
        if (strlen(id) != SNAG_ID_HEX_LEN || !snag_hex_is_lower(id, SNAG_ID_HEX_LEN) ||
            snag_json_string(job, "workdir")[0] != '/' ||
            snag_json_string(job, "shell")[0] != '/') return false;
        for (size_t j = 0u; j < i; ++j)
            if (!strcmp(id, snag_json_string(json_array_get(jobs, j), "id"))) return false;
    }
    return true;
}
