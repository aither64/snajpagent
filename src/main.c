/* SPDX-License-Identifier: GPL-2.0-only */
#include "app.h"
#include "auth.h"
#include "base.h"
#include "cli.h"
#include "history_helper.h"
#include "login.h"
#include "mcp.h"
#include "office.h"
#include "render.h"
#include "remote.h"
#include "send.h"
#include "session_client.h"
#include "snajpagent.h"
#include "skills.h"
#include "stop_evidence.h"
#include "store_convert.h"
#include "store_optimize.h"
#include "top.h"
#include "vm.h"
#include "ui.h"
#ifdef _WIN32
#include "process_host.h"
#endif

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int
run(int argc, char **argv)
{
    struct snag_cli cli;
    char error[256] = "usage error";
    int rc;

    snag_ignore_sigpipe();
#ifndef _WIN32
    if (argc > 1 && !strcmp(argv[1], "--internal-stop-evidence-v1"))
        return snag_stop_evidence_main(argc - 2, argv + 2);
#endif
#ifdef __linux__
    if (argc > 1 && !strcmp(argv[1], "--internal-managed-new-v1"))
        return snag_app_managed_new_main(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--internal-codex-enrollment-v1"))
        return snag_auth_enrollment_main(argc);
    if (argc > 1 && !strcmp(argv[1], "--internal-session-attach-fd")) {
        return snag_session_client_inherited_main(argc);
    }
#endif
#if SNAJPAGENT_VM
    if (argc > 1 && !strcmp(argv[1], "--internal-history-v1"))
        return snag_history_helper_main(argc - 2, argv + 2);
#endif
    if (argc == 3 && !strcmp(argv[1], "--internal-ui-frontend"))
        return snag_ui_frontend_main(argv[2]);
    if (argc > 1 && !strcmp(argv[1], "skills")) return snag_skills_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "remote")) return snag_remote_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "vm")) return snag_vm_main(argc - 2, argv + 2, argv[0]);
    if (argc > 1 && !strcmp(argv[1], "convert")) {
        return snag_convert_main(argc - 2, argv + 2);
    }
    if (argc > 1 && !strcmp(argv[1], "optimize"))
        return snag_optimize_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "top")) return snag_top_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "send")) return snag_send_main(argc - 2, argv + 2);
    snag_office_program(argv[0]);
    if (argc > 1 && !strcmp(argv[1], "--internal-session-owner"))
        return snag_app_owner_main(argc, argv);
    (void)snag_office_worker(argc,argv);
    snag_cli_init(&cli);
    if (snag_cli_parse(&cli, argc, argv, error, sizeof(error)) < 0) {
        struct snag_render render;
        snag_render_init(&render, 0u);
        snag_render_set_color(&render, snag_cli_color(&cli, SNAG_COLOR_AUTO));
        (void)snag_render_error_ctx(&render, error);
        snag_cli_usage(STDERR_FILENO);
        snag_cli_free(&cli);
        return 2;
    }
    if (cli.help) {
        snag_cli_help(cli.manual);
        snag_cli_free(&cli);
        return 0;
    }
    if (cli.version) {
        (void)printf("%s\n", SNAJPAGENT_IDENTITY);
        snag_cli_free(&cli);
        return 0;
    }
    {
        bool handled = false;
        rc = cli.mcp ? snag_mcp_cli(&cli) : snag_login_dispatch(&cli, &handled);
        if (cli.mcp) handled = true;
        if (!handled) rc = snag_app_run(&cli, argv[0]);
    }
    snag_cli_free(&cli);
    return rc;
}

#ifdef _WIN32
/* Use native wide CRT startup (-municode); never apply the ANSI codepage. */
int
wmain(int argc, wchar_t **wide)
{
    int internal = snag_output_broker_main(argc, wide);
    if (internal >= 0) return internal;
    char **argv = snag_wide_arguments(argc, wide);
    if (!argv) {
        (void)fprintf(stderr, "snajpagent: command-line arguments are not valid Unicode\n");
        return 2;
    }
    int rc = run(argc, argv);
    snag_arguments_free(argv);
    return rc;
}
#else
int
main(int argc, char **argv)
{
    return run(argc, argv);
}
#endif
