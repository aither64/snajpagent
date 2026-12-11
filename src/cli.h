/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_CLI_H
#define SNAJPAGENT_CLI_H

#include "config.h"
#include "instructions.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SNAG_CLI_IRC_CLIENT_MAX 16u

enum snag_cli_auth_command {
    SNAG_CLI_AUTH_NONE, SNAG_CLI_LOGIN, SNAG_CLI_LOGIN_STATUS, SNAG_CLI_LOGOUT };

enum snag_cli_view { SNAG_CLI_VIEW_DEFAULT, SNAG_CLI_VIEW_CHAT, SNAG_CLI_VIEW_ROLLOUT };

struct snag_cli {
    int mcp_argc;
    char **mcp_argv;
    bool mcp;
    enum snag_cli_auth_command auth_command;
    bool openai_device_auth;
    bool meta_device_auth;
    bool with_api_key;
    bool with_access_token;
    const char *auth_provider;
    bool resume;
    bool debug; /* Invocation-local diagnostics; never restored from session options. */
    bool attach;
    bool execute;
    bool list;
    uint64_t list_stored;
    bool last;
    bool prompt_after_dashdash;
    bool help;
    bool manual;
    bool update_model_cache;
    bool version;
    uint8_t view; /* enum snag_cli_view, packed with flags to preserve CLI copy size. */
    unsigned int verbosity;
    /* Immutable option values borrow argv for the lifetime of the CLI. */
    const char *color, *markdown; /* NULL means use configuration. */
    struct snag_instruction_set doc_instructions;
    const char *dotdir;
    const char *auth_dir;
    const char *model;
    const char *provider;
    const char *effort;
    const char *config_path;
    const char *irc_listen;
    bool irc_no_listen;
    bool irc_no_client;
    const char *irc_clients[SNAG_CLI_IRC_CLIENT_MAX];
    size_t irc_client_count;
    const char *irc_model_nick;
    const char *irc_operator_nick;
    const char *irc_room_name;
    const char *resume_id;
    const char *attach_id;
    const char *session_name;
    char *prompt;
};

void snag_cli_init(struct snag_cli *cli);
enum snag_color_mode snag_cli_color(const struct snag_cli *cli, enum snag_color_mode fallback);
bool snag_cli_markdown(const struct snag_cli *cli, bool fallback);
void snag_cli_free(struct snag_cli *cli);
int snag_cli_parse(struct snag_cli *cli, int argc, char **argv, char *error, size_t error_size);
void snag_cli_usage(int fd);
void snag_cli_help(bool manual);

#endif
