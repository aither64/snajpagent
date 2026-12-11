/* SPDX-License-Identifier: GPL-2.0-only */
#include "cli.h"
#include "base.h"
#include "config.h"
#include "snajpagent.h"
#include "store.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#endif

void
snag_cli_init(struct snag_cli *cli)
{
    memset(cli, 0, sizeof(*cli));
    cli->list_stored = 10u;
}

enum snag_color_mode
snag_cli_color(const struct snag_cli *cli, enum snag_color_mode fallback)
{
    if (cli->color) {
        if (!strcmp(cli->color, "auto")) return SNAG_COLOR_AUTO;
        if (!strcmp(cli->color, "always")) return SNAG_COLOR_ALWAYS;
        if (!strcmp(cli->color, "never")) return SNAG_COLOR_NEVER;
    }
    return fallback;
}

bool
snag_cli_markdown(const struct snag_cli *cli, bool fallback)
{
    return cli->markdown ? !strcmp(cli->markdown, "--markdown") : fallback;
}

void
snag_cli_free(struct snag_cli *cli)
{
    snag_instructions_free(&cli->doc_instructions);
    free(cli->prompt);
    snag_cli_init(cli);
}

static int
add_client(struct snag_cli *cli, const char *value, char *error, size_t error_size)
{
    if (cli->irc_client_count >= SNAG_CLI_IRC_CLIENT_MAX)
        return snag_fail(error, error_size, E2BIG, "at most %u -c options are supported",
            SNAG_CLI_IRC_CLIENT_MAX);
    if (strlen(value) > SNAG_CONFIG_URL_MAX)
        return snag_fail(error, error_size, EOVERFLOW, "-c endpoint is too long or unavailable");
    for (size_t i = 0; i < cli->irc_client_count; ++i)
        if (strcmp(cli->irc_clients[i], value) == 0)
            return snag_fail(error, error_size, EINVAL, "duplicate -c endpoint");
    cli->irc_clients[cli->irc_client_count++] = value;
    return 0;
}

static int
set_once(const char **slot, const char *value, const char *name, char *error, size_t error_size)
{
    if (*slot) return snag_fail(error, error_size, EINVAL, "duplicate %s option", name);
    if (strlen(value) > SNAG_PATH_MAX_BYTES)
        return snag_fail(
            error, error_size, EOVERFLOW, "%s argument is too long or unavailable", name);
    *slot = value;
    return 0;
}

static const char *
option_argument(int argc, char **argv, int *index, const char *attached, const char *name,
    char *error, size_t error_size)
{
    if (attached && *attached) return attached;
    if (*index + 1 >= argc) {
        (void)snag_fail(error, error_size, EINVAL, "%s requires an argument", name);
        return NULL;
    }
    ++*index;
    return argv[*index];
}

static const char *
optional_endpoint(int argc, char **argv, int *index, const char *attached)
{
    if (attached && *attached) return attached;
    if (*index + 1 < argc && strcmp(argv[*index + 1], "--") != 0 && argv[*index + 1][0] != '-') {
        ++*index;
        return argv[*index];
    }
    return "localhost:6667";
}

static int
parse_color_value(
    struct snag_cli *cli, const char *value, const char *name, char *error, size_t error_size)
{
    if (!snag_string_in(value, "auto always never"))
        return snag_fail(error, error_size, EINVAL, "%s accepts auto, always, or never", name);
    return set_once(&cli->color, value, name, error, error_size);
}

static int
read_execute_prompt(struct snag_cli *cli, char *error, size_t error_size)
{
    struct snag_buf prompt = {.max = SNAG_MAX_DIRECT_PROMPT + 2u};

    if (snag_isatty(STDIN_FILENO) == 1) {
        if (cli->resume) return 0;
        return snag_fail(
            error, error_size, EINVAL, "-e requires a prompt after -- or non-terminal stdin");
    }
    int rc = snag_buf_read(&prompt, STDIN_FILENO);
    if (rc < 0) {
        snag_errorf(error, error_size,
            rc == -2 ? "stdin prompt is invalid or exceeds 1 MiB"
                     : "stdin prompt could not be read");
        snag_buf_free(&prompt);
        return -1;
    }
    if (prompt.len != 0u && prompt.data[prompt.len - 1u] == '\n') {
        --prompt.len;
        if (prompt.len != 0u && prompt.data[prompt.len - 1u] == '\r') --prompt.len;
    }
    if (prompt.len == 0u && cli->resume) {
        snag_buf_free(&prompt);
        return 0;
    }
    if (prompt.len == 0u || prompt.len > SNAG_MAX_DIRECT_PROMPT ||
        !snag_utf8_valid(prompt.data, prompt.len, true) || snag_buf_terminate(&prompt) < 0) {
        snag_errorf(error, error_size, "stdin prompt is empty, invalid, or exceeds 1 MiB");
        snag_buf_free(&prompt);
        return snag_errno(EINVAL);
    }
    cli->prompt = (char *)prompt.data;
    return 0;
}

static int
parse_auth_command(
    struct snag_cli *cli, int argc, char **argv, int first, char *error, size_t error_size)
{
    cli->auth_command = strcmp(argv[first], "logout") == 0 ? SNAG_CLI_LOGOUT : SNAG_CLI_LOGIN;
    if (cli->auth_command == SNAG_CLI_LOGIN && first + 1 < argc &&
        strcmp(argv[first + 1], "status") == 0) {
        cli->auth_command = SNAG_CLI_LOGIN_STATUS;
        ++first;
    }
    for (int i = first + 1; i < argc; ++i) {
        if (strcmp(argv[i], "--openai-device-auth") == 0 && !cli->openai_device_auth)
            cli->openai_device_auth = true;
        else if (strcmp(argv[i], "--meta-device-auth") == 0 && !cli->meta_device_auth)
            cli->meta_device_auth = true;
        else if (strcmp(argv[i], "--with-api-key") == 0 && !cli->with_api_key)
            cli->with_api_key = true;
        else if (!strcmp(argv[i], "--with-access-token") && !cli->with_access_token)
            cli->with_access_token = true;
        else if (argv[i][0] != '-' && !cli->auth_provider) {
            if (strlen(argv[i]) > SNAG_CONFIG_PROVIDER_NAME_MAX) {
                errno = EOVERFLOW;
                goto invalid;
            }
            cli->auth_provider = argv[i];
        } else
            goto invalid;
    }
    if (cli->update_model_cache || cli->list || cli->last || cli->provider || cli->session_name ||
        cli->irc_listen || cli->irc_client_count || cli->doc_instructions.count ||
        cli->irc_no_listen || cli->irc_no_client || cli->irc_model_nick || cli->irc_operator_nick ||
        cli->irc_room_name ||
        (cli->openai_device_auth + cli->meta_device_auth + cli->with_api_key +
                cli->with_access_token >
            1) ||
        (cli->auth_command != SNAG_CLI_LOGIN &&
            (cli->openai_device_auth || cli->meta_device_auth || cli->with_api_key ||
                cli->with_access_token || cli->model || cli->effort)))
        goto invalid;
    return 0;
invalid:
    snag_errorf(
        error, error_size, "invalid login/logout arguments; put common options before the command");
    return -1;
}

static int
parse_options(
    struct snag_cli *cli, int argc, char **argv, int *index, char *error, size_t error_size)
{
    const struct option {
        const char *name;
        char short_name;
        bool argument;
        const char **slot;
        bool *toggle;
    } options[] = {
        {NULL, 'm', true, &cli->model, NULL},
        {"--model-nick", 'n', true, &cli->irc_model_nick, NULL},
        {"--name", 'N', true, &cli->session_name, NULL},
        {"--operator-nick", 'o', true, &cli->irc_operator_nick, NULL},
        {"--room-name", 'r', true, &cli->irc_room_name, NULL},
        {"--dotdir", 0, true, &cli->dotdir, NULL},
        {"--auth-dir", 0, true, &cli->auth_dir, NULL},
        {"--provider", 0, true, &cli->provider, NULL},
        {"--config", 0, true, &cli->config_path, NULL},
        {"--view", 0, true, NULL, NULL},
        {"--effort", 0, true, &cli->effort, NULL},
        {"--listen", 's', true, &cli->irc_listen, NULL},
        {"--client", 'c', true, NULL, NULL},
        {"--last", 0, false, NULL, &cli->last},
        {"--resume", 0, false, NULL, &cli->resume},
        {"--debug", 0, false, NULL, &cli->debug},
        {"--attach", 'A', false, NULL, &cli->attach},
        {"--no-listen", 0, false, NULL, &cli->irc_no_listen},
        {"--no-client", 0, false, NULL, &cli->irc_no_client},
        {NULL, 'e', false, NULL, &cli->execute},
        {NULL, 'l', true, NULL, &cli->list},
        {"--help", 'h', false, NULL, &cli->help},
        {"--update-model-cache", 0, false, NULL, &cli->update_model_cache},
        {NULL, 'V', false, NULL, &cli->version},
        {NULL, 'v', false, NULL, NULL},
        {NULL, 'd', true, NULL, NULL},
        {"--color", 0, true, NULL, NULL},
        {"--no-color", 0, false, NULL, NULL},
        {"--markdown", 0, false, NULL, NULL},
        {"--no-markdown", 0, false, NULL, NULL},
    };
    const char *arg = argv[*index], *p = arg + 1;
    bool long_option = *p == '-';

    if (!strcmp(arg, "-dl")) {
        const char *label = option_argument(argc, argv, index, NULL, "-dl", error, error_size);
        return label ? snag_instructions_label_last(&cli->doc_instructions, label, error,
                                     error_size)
                     : -1;
    }

    do {
        const struct option *option = NULL;
        const char *attached = NULL;
        char short_name[] = {'-', *p, '\0'};
        for (size_t j = 0; j < sizeof(options) / sizeof(options[0]); ++j) {
            const struct option *candidate = &options[j];
            if (long_option) {
                if (!candidate->name) continue;
                size_t len = strlen(candidate->name);
                if (strncmp(arg, candidate->name, len) ||
                    (arg[len] && !(candidate->argument && arg[len] == '=')))
                    continue;
                attached = arg[len] ? arg + len + 1u : NULL;
            } else {
                if (candidate->short_name != *p) continue;
                attached = p + 1;
            }
            option = candidate;
            break;
        }
        if (!option) {
            snag_errorf(error, error_size, "unknown option %s", long_option ? arg : short_name);
            if (!long_option) errno = EINVAL;
            return -1;
        }
        const char *name = long_option ? option->name : short_name;
        char flag = option->short_name;
        if (option->toggle) {
            if (*option->toggle && flag != 'h' && flag != 'V')
                return snag_errorf(error, error_size, "duplicate %s option", name);
            *option->toggle = true;
            if (flag == 'h' && long_option) cli->manual = true;
            if (flag == 'l') {
                const char *count = attached && *attached ? attached : NULL;
                if (!count && *index + 1 < argc && argv[*index + 1][0] != '-')
                    count = argv[++*index];
                if (count && snag_parse_count(count, &cli->list_stored) < 0)
                    return snag_errorf(error, error_size, "-l count must be a nonnegative integer");
            }
        } else if (flag == 'v') {
            if (cli->verbosity == SNAG_VERBOSITY_MAX)
                return snag_errorf(error, error_size, "at most six -v flags are allowed");
            ++cli->verbosity;
        } else if (flag == 'c' || flag == 's') {
            if (long_option && attached && !*attached)
                return snag_fail(
                    error, error_size, EINVAL, "%s= requires a nonempty endpoint", name);
            const char *value = optional_endpoint(argc, argv, index, attached);
            if ((flag == 'c' ? add_client(cli, value, error, error_size)
                             : set_once(option->slot, value, name, error, error_size)) < 0)
                return -1;
        } else if (option->slot || flag == 'd') {
            if (option->slot == &cli->auth_dir && attached && !*attached)
                return snag_errorf(error, error_size, "--auth-dir requires a directory");
            const char *value =
                option_argument(argc, argv, index, attached, name, error, error_size);
            if (!value || (option->slot ? set_once(option->slot, value, name, error, error_size)
                                        : snag_instructions_add_directory(&cli->doc_instructions,
                                              value, error, error_size)) < 0)
                return -1;
        } else if (!strcmp(name, "--view")) {
            if (cli->view) return snag_errorf(error, error_size, "duplicate --view option");
            const char *value =
                option_argument(argc, argv, index, attached, name, error, error_size);
            if (!value) return -1;
            if (!snag_string_in(value, "chat rollout"))
                return snag_errorf(error, error_size, "--view requires chat or rollout");
            cli->view = !strcmp(value, "chat") ? SNAG_CLI_VIEW_CHAT : SNAG_CLI_VIEW_ROLLOUT;
        } else if (strcmp(name, "--color") == 0) {
            if (!attached && *index + 1 < argc &&
                snag_string_in(argv[*index + 1], "auto always never"))
                attached = argv[++*index];
            if (parse_color_value(cli, attached ? attached : "always", name, error, error_size) < 0)
                return -1;
        } else if (strcmp(name, "--no-color") == 0) {
            if (set_once(&cli->color, "never", name, error, error_size) < 0) return -1;
        } else if (set_once(&cli->markdown, name, name, error, error_size) < 0) {
            return -1;
        }
        if (long_option || option->argument) return 0;
    } while (*++p);
    return 0;
}

static char *
join_prompt_words(char *const *words, size_t count)
{
    struct snag_buf buf = {.max = SNAG_MAX_DIRECT_PROMPT + 1u};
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

int
snag_cli_parse(struct snag_cli *cli, int argc, char **argv, char *error, size_t error_size)
{
    int i;
    int positional = -1;
    bool dashdash = false;

    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            dashdash = true;
            positional = i + 1;
            break;
        }
        if (arg[0] != '-' || arg[1] == '\0') {
            positional = i;
            break;
        }
        if (parse_options(cli, argc, argv, &i, error, error_size) < 0) return -1;
    }
    if ((cli->resume || cli->attach) && positional >= 0 && !dashdash && !cli->last) {
        if (strlen(argv[positional]) > SNAG_ID_HEX_LEN)
            return snag_fail(error, error_size, EOVERFLOW, "session id is too long or unavailable");
        if (cli->attach)
            cli->attach_id = argv[positional];
        else
            cli->resume_id = argv[positional];
        ++positional;
        while (positional < argc) {
            const char *tail = argv[positional];
            if (strcmp(tail, "--") == 0) {
                dashdash = true;
                ++positional;
                break;
            }
            if (tail[0] != '-' || tail[1] == '\0') break;
            int tail_index = positional;
            if (parse_options(cli, argc, argv, &tail_index, error, error_size) < 0) return -1;
            positional = tail_index + 1;
        }
        if (positional < argc && !dashdash)
            return snag_errorf(error, error_size,
                cli->attach ? "--attach accepts one session id"
                            : "resume follow-up must follow --");
    }
    if ((cli->help || cli->version) &&
        (argc != 2 || (strcmp(argv[1], "-h") != 0 && strcmp(argv[1], "--help") != 0 &&
                          strcmp(argv[1], "-V") != 0)))
        return snag_errorf(error, error_size, "-h, --help and -V must stand alone");
    if (cli->help || cli->version) return 0;
    if (cli->session_name) {
        if (!snag_session_name_valid(cli->session_name)) {
            return snag_errorf(error, error_size,
                "session name must be nonempty UTF-8 without control characters, "
                "within 16 KiB");
        }
        if (cli->resume_id || cli->attach_id || cli->last) {
            return snag_errorf(error, error_size, "select a session by name, id, or --last");
        }
    }
    if (cli->attach) {
        if (cli->resume || cli->execute || cli->list || cli->last || dashdash ||
            (positional >= 0 && positional < argc) || cli->doc_instructions.count || cli->model ||
            cli->provider || cli->effort || cli->verbosity || cli->config_path || cli->auth_dir ||
            cli->update_model_cache || cli->color || cli->markdown || cli->view ||
            cli->irc_listen ||
            cli->irc_no_listen || cli->irc_no_client || cli->irc_client_count ||
            cli->irc_model_nick || cli->irc_operator_nick || cli->irc_room_name)
            return snag_errorf(error, error_size,
                "--attach accepts only --dotdir and a live session id or -N NAME");
        return 0;
    }
    if (cli->execute && cli->view)
        return snag_errorf(error, error_size, "--view selects an interactive view; omit -e");
    if ((cli->irc_no_listen && cli->irc_listen) || (cli->irc_no_client && cli->irc_client_count))
        return snag_errorf(error, error_size, "conflicting positive and negative IRC role options");
    if (cli->list && positional >= 0 && positional < argc)
        return snag_errorf(error, error_size, "-l accepts one optional stored-session count");
    if (!cli->execute && !cli->resume && !dashdash && positional >= 0 &&
        !strcmp(argv[positional], "mcp")) {
        if (cli->auth_dir)
            return snag_errorf(error, error_size, "--auth-dir is for provider credentials");
        cli->mcp = true;
        cli->mcp_argc = argc - positional - 1;
        cli->mcp_argv = argv + positional + 1;
        return 0;
    }
    if (!cli->execute && !cli->resume && !dashdash && positional >= 0 &&
        (strcmp(argv[positional], "login") == 0 || strcmp(argv[positional], "logout") == 0))
        return parse_auth_command(cli, argc, argv, positional, error, error_size);
    if (cli->list && cli->auth_dir && !cli->update_model_cache)
        return snag_errorf(error, error_size, "-l uses --auth-dir with --update-model-cache");
    if (cli->list && (cli->resume || cli->execute || cli->last || cli->session_name ||
                         cli->doc_instructions.count || cli->model || cli->provider ||
                         cli->effort || cli->verbosity || cli->irc_listen || cli->irc_no_listen ||
                         cli->irc_no_client || cli->irc_client_count || cli->irc_model_nick ||
                         cli->irc_operator_nick || cli->irc_room_name))
        return snag_errorf(error, error_size,
            "-l accepts only --config, --dotdir, --update-model-cache, "
            "and presentation options");
    if (cli->execute && (cli->irc_listen || cli->irc_client_count || cli->irc_model_nick ||
                            cli->irc_operator_nick || cli->irc_room_name))
        return snag_errorf(error, error_size, "-e cannot be combined with network options");
    if ((cli->irc_listen || cli->irc_client_count) && positional >= 0 && !dashdash && !cli->resume)
        return snag_errorf(error, error_size, "networked initial chat text must follow --");
    if (cli->last && !cli->resume)
        return snag_errorf(error, error_size, "--last requires --resume");
    if (cli->model &&
        !snag_text_valid(cli->model, 1u,
            SNAG_CONFIG_MODEL_MAX + SNAG_CONFIG_PROVIDER_NAME_MAX + SNAG_CONFIG_EFFORT_MAX + 1u))
        return snag_errorf(error, error_size, "model exceeds the supported structural bounds");
    if (cli->provider && !snag_text_valid(cli->provider, 1u, SNAG_CONFIG_PROVIDER_NAME_MAX))
        return snag_errorf(error, error_size, "provider name is empty or oversized");
    if (cli->effort && !snag_text_valid(cli->effort, 1u, SNAG_CONFIG_EFFORT_MAX - 1u))
        return snag_errorf(
            error, error_size, "reasoning effort exceeds the supported structural bounds");
    if (cli->resume) {
        if (!cli->resume_id && positional >= 0 && !dashdash && !cli->last) {
            if (strlen(argv[positional]) > SNAG_ID_HEX_LEN)
                return snag_fail(
                    error, error_size, EOVERFLOW, "session id is too long or unavailable");
            cli->resume_id = argv[positional];
            ++positional;
            if (positional < argc) {
                if (strcmp(argv[positional], "--") != 0)
                    return snag_errorf(error, error_size, "resume follow-up must follow --");
                dashdash = true;
                ++positional;
            }
        }
        if (cli->last && positional >= 0 && !dashdash)
            return snag_errorf(error, error_size, "--last cannot be combined with a session id");
        if (positional >= 0 && positional < argc) {
            cli->prompt = join_prompt_words(argv + positional, (size_t)(argc - positional));
            if (!cli->prompt)
                return snag_errorf(error, error_size, "prompt is invalid or exceeds 1 MiB");
        }
    } else if (!cli->list && positional >= 0 && positional < argc) {
        if (cli->execute && !dashdash)
            return snag_errorf(error, error_size, "-e requires -- before its prompt");
        cli->prompt = join_prompt_words(argv + positional, (size_t)(argc - positional));
        if (!cli->prompt) return -1;
    }
    if (cli->execute && !cli->prompt && read_execute_prompt(cli, error, error_size) < 0) return -1;
    if (cli->execute && cli->prompt && !*cli->prompt)
        return snag_errorf(error, error_size, "-e requires a nonempty prompt");
    cli->prompt_after_dashdash = dashdash;
    return 0;
}

void
snag_cli_usage(int fd)
{
    static const char text[] =
        "usage: " SNAJPAGENT_NAME " [OPTIONS] [--] [INITIAL PROMPT...]\n"
        "       " SNAJPAGENT_NAME
        " --resume [OPTIONS] [SESSION_ID|-N NAME|--last] [-- FOLLOW-UP...]\n"
        "       " SNAJPAGENT_NAME " --attach [--dotdir DIR] [SESSION_ID|-N NAME] (alias -A)\n"
        "       " SNAJPAGENT_NAME " -e [OPTIONS] [-- PROMPT...]\n"
        "       " SNAJPAGENT_NAME " send [--dotdir DIR] SESSION_ID [-- PROMPT...]\n"
        "       " SNAJPAGENT_NAME " -l [N] [OPTIONS]\n"
        "       " SNAJPAGENT_NAME " vm [--dotdir DIR] [-N NAME|--resume WORKSPACE|--last|-l [N]]\n"
        "       " SNAJPAGENT_NAME " skills [--dotdir DIR] COMMAND [ARGS] (see skills --help)\n"
        "       " SNAJPAGENT_NAME " convert [--dotdir DIR] [--jobs N]\n"
        "       " SNAJPAGENT_NAME " optimize [--dotdir DIR]\n"
        "       " SNAJPAGENT_NAME " remote [--config PATH] [--dotdir PATH] [--] [COMMAND ARG...]\n"
        "       " SNAJPAGENT_NAME " top [--config PATH] [--dotdir PATH] [OPTIONS]\n"
        "       " SNAJPAGENT_NAME " [OPTIONS] login [PROVIDER] [AUTH_OPTION]\n"
        "       AUTH_OPTION: --openai-device-auth | --meta-device-auth |\n"
        "                    --with-api-key | --with-access-token\n"
        "       " SNAJPAGENT_NAME " [OPTIONS] login status [PROVIDER]\n"
        "       " SNAJPAGENT_NAME " [OPTIONS] mcp list|status|tools|reload|login|logout [SERVER]\n"
        "       " SNAJPAGENT_NAME " [OPTIONS] logout [PROVIDER]\n"
        "  -s, --listen[=ENDPOINT]      host the IRC server on ENDPOINT\n"
        "  -c, --client[=ENDPOINT]      connect to IRC; repeatable\n"
        "      --all-skills  Include unapproved/banned packages in operator skill inspection\n"
        "      --no-listen              suppress the configured listener\n"
        "      --no-client              suppress configured outgoing connections\n"
        "  -n, --model-nick NICK        model nick (default agent0)\n"
        "  -N, --name NAME              name a new session; select by name on attach/resume\n"
        "  -o, --operator-nick NICK     local operator nick\n"
        "  -r, --room-name ROOM         hosted room name\n"
        "      --dotdir DIR             private application directory\n"
        "      --auth-dir DIR           existing private provider credential directory\n"
        "      --config FILE            explicit configuration file\n"
        "      --provider NAME          select a configured provider (also on resume)\n"
        "      --effort LEVEL           reasoning effort override\n"
        "      --update-model-cache     refresh the provider model catalog\n"
        "      --color[=WHEN]            auto, always, or never\n"
        "      --no-color               alias for --color=never\n"
        "      --markdown               render model Markdown (default)\n"
        "      --no-markdown            show model Markdown literally\n"
        "      --view VIEW              start in chat or rollout (saved on resume)\n"
        "  -d DIR                       additional working docs with AGENTS.md; repeatable\n"
        "  -dl LABEL                   label the preceding -d directory\n"
        "  -m [PROVIDER/]MODEL[/EFFORT][:CONTEXT]  model/context on start or resume\n"
        "  -v                           exact detail level: repeat 1 through 6 times\n"
        "                               1 tools; 2 previews; 3 full tools;\n"
        "                               4 debug; 5 protocol; 6 wire (default 0)\n"
        "      --debug                 detailed voice journal diagnostics for this launch\n"
        "      --resume [ID|--last]      attach if running; resume if stored\n"
        "  -e                           one-shot execution (prompt/stdin, or saved work on "
        "resume)\n"
        "  -l [N]                       list running sessions, then N recent stored sessions\n"
        "                               (default 10; zero for running only)\n"
        "  -h                           show short help\n"
        "      --help                   open the manual (short help if unavailable)\n"
        "  -V                           show version\n";
    (void)snag_write_full(fd, text, sizeof(text) - 1u);
}

void
snag_cli_help(bool manual)
{
#ifndef _WIN32
    if (manual) {
        int status;
        pid_t child = fork(), got;
        if (child == 0) {
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) {
                (void)dup2(fd, STDERR_FILENO);
                if (fd != STDERR_FILENO) (void)close(fd);
            }
            execlp("man", "man", "1", SNAJPAGENT_NAME, (char *)NULL);
            _exit(127);
        }
        if (child > 0) {
            do {
                got = waitpid(child, &status, 0);
            } while (got < 0 && errno == EINTR);
            if (got == child && WIFEXITED(status) && WEXITSTATUS(status) == 0) return;
        }
    }
#else
    (void)manual;
#endif
    snag_cli_usage(STDOUT_FILENO);
}
