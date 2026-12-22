/* SPDX-License-Identifier: GPL-2.0-only */
#include "instructions.h"
#include "json.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    assert(fwrite(text, 1u, strlen(text), f) == strlen(text));
    assert(fclose(f) == 0);
}

static void
mkdir_checked(const char *path)
{
    assert(mkdir(path, 0700) == 0 || errno == EEXIST);
}

int
main(void)
{
    char temp[] = "/tmp/snajpagent-instructions-XXXXXX";
    char home[4096];
    char config[4096];
    char repo[4096];
    char sub[4096];
    char leaf[4096];
    char path[4096];
    char error[256];
    json_t *metadata;

    assert(mkdtemp(temp));
    /* /tmp is a symlink on macOS; discovery returns canonical paths. */
    char *canonical = realpath(temp, NULL);
    assert(canonical);
    assert(snprintf(home, sizeof(home), "%s/home", canonical) > 0);
    assert(snprintf(config, sizeof(config), "%s/.config/snajpagent", home) > 0);
    assert(snprintf(repo, sizeof(repo), "%s/repo", canonical) > 0);
    assert(snprintf(sub, sizeof(sub), "%s/sub", repo) > 0);
    assert(snprintf(leaf, sizeof(leaf), "%s/leaf", sub) > 0);
    mkdir_checked(home);
    assert(snprintf(path, sizeof(path), "%s/.config", home) > 0);
    mkdir_checked(path);
    mkdir_checked(config);
    mkdir_checked(repo);
    mkdir_checked(sub);
    mkdir_checked(leaf);
    assert(snprintf(path, sizeof(path), "%s/.git", repo) > 0);
    mkdir_checked(path);
    assert(setenv("HOME", home, 1) == 0);
    assert(unsetenv("XDG_CONFIG_HOME") == 0);

    assert(snprintf(path, sizeof(path), "%s/AGENTS.override.md", config) > 0);
    write_file(path, "global override\n");
    assert(snprintf(path, sizeof(path), "%s/AGENTS.md", repo) > 0);
    write_file(path, "root guidance\n");
    assert(snprintf(path, sizeof(path), "%s/AGENTS.override.md", sub) > 0);
    write_file(path, "sub override\n");
    assert(snprintf(path, sizeof(path), "%s/AGENTS.md", leaf) > 0);
    write_file(path, "leaf guidance\n");

    struct snag_instruction_set set = {0};
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) == 0);
    assert(set.count == 4u);
    assert(strstr(set.paths[0], "/snajpagent/AGENTS.override.md") != NULL);
    assert(strstr(set.paths[1], "/repo/AGENTS.md") != NULL);
    assert(strstr(set.paths[2], "/sub/AGENTS.override.md") != NULL);
    assert(strcmp(set.paths[3], path) == 0);
    assert(snag_instructions_add_directory(&set, leaf, error, sizeof(error)) == 0);
    assert(set.count == 4u); /* repeated roots do not duplicate pointers */
    assert(snag_instructions_label_last(&set, "Project guidance", error, sizeof(error)) == 0);
    metadata = snag_instructions_metadata_json(&set);
    assert(metadata);
    assert(snag_instructions_metadata_valid(metadata, error, sizeof(error)) == 0);
    assert(snag_instructions_match_metadata(&set, metadata, error, sizeof(error)) == 0);
    assert(json_is_object(json_array_get(metadata, 3u)));
    assert(!strcmp(json_string_value(json_object_get(json_array_get(metadata, 3u), "label")),
        "Project guidance"));
    assert(snag_instructions_label_last(&set, "Duplicate", error, sizeof(error)) < 0);
    write_file(path, "Changed after discovery; only pointers are frozen.\n");
    assert(snag_instructions_match_metadata(&set, metadata, error, sizeof(error)) == 0);
    assert(json_array_append_new(metadata, json_string(path)) == 0);
    assert(snag_instructions_metadata_valid(metadata, error, sizeof(error)) < 0);
    json_array_clear(metadata);
    assert(json_array_append_new(metadata, json_string("relative/AGENTS.md")) == 0);
    assert(snag_instructions_metadata_valid(metadata, error, sizeof(error)) < 0);
    json_decref(metadata);
    snag_instructions_free(&set);

    assert(snprintf(path, sizeof(path), "%s/AGENTS.override.md", leaf) > 0);
    write_file(path, "bad\xff\n");
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) == 0);
    assert(strcmp(set.paths[3], path) == 0); /* content is not read by discovery */
    (void)unlink(path);
    assert(symlink("AGENTS.md", path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) == 0);
    char target[4096];
    assert(snprintf(target, sizeof(target), "%s/AGENTS.md", leaf) > 0);
    assert(set.count == 4u && strcmp(set.paths[3], target) == 0);
    assert(snag_instructions_add_file(&set, path, error, sizeof(error)) == 0);
    assert(set.count == 4u);
    assert(unlink(path) == 0);
    assert(symlink(target, path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) == 0);
    assert(set.count == 4u && strcmp(set.paths[3], target) == 0);
    assert(unlink(path) == 0);
    assert(symlink("missing-guidance", path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) < 0);
    assert(errno == ENOENT);
    assert(unlink(path) == 0);
    assert(symlink("AGENTS.override.md", path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) < 0);
    assert(errno == ELOOP);
    assert(unlink(path) == 0);
    assert(symlink(".", path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) < 0);
    assert(errno == EINVAL);
    assert(unlink(path) == 0);
    assert(snag_instructions_add_directory(&set, temp, error, sizeof(error)) < 0);
    assert(snag_instructions_add_directory(&set, "", error, sizeof(error)) < 0);
    assert(snprintf(path, sizeof(path), "%s/.git", sub) > 0);
    assert(symlink("../repo/.git", path) == 0);
    assert(snag_instructions_discover(&set, leaf, error, sizeof(error)) < 0);
    assert(errno == EINVAL);
    (void)unlink(path);
    snag_instructions_free(&set);

    /* A vanished cwd retains global guidance so a turn can recover with cd. */
    assert(snprintf(path, sizeof(path), "%s/missing/work", canonical) > 0);
    assert(snag_instructions_discover(&set, path, error, sizeof(error)) == 0);
    assert(set.count == 1u);
    assert(strstr(set.paths[0], "/snajpagent/AGENTS.override.md"));
    assert(snprintf(path, sizeof(path), "%s/not-a-directory", canonical) > 0);
    write_file(path, "file\n");
    assert(snag_instructions_discover(&set, path, error, sizeof(error)) == 0);
    assert(set.count == 1u);
    assert(snprintf(path, sizeof(path), "%s/not-a-directory/child", canonical) > 0);
    assert(snag_instructions_discover(&set, path, error, sizeof(error)) == 0);
    assert(set.count == 1u);
    snag_instructions_free(&set);
    assert(snag_instructions_discover(&set, "", error, sizeof(error)) < 0);
    assert(snag_instructions_discover(&set, "/missing-\xff", error, sizeof(error)) < 0);
    assert(snprintf(path, sizeof(path), "%s/cwd-loop", canonical) > 0);
    assert(symlink("cwd-loop", path) == 0);
    assert(snag_instructions_discover(&set, path, error, sizeof(error)) == 0);
    assert(set.count == 1u);
    assert(strstr(set.paths[0], "/snajpagent/AGENTS.override.md"));
    assert(snag_instructions_add_directory(&set, path, error, sizeof(error)) < 0);
    assert(unlink(path) == 0);
    snag_instructions_free(&set);

    /* The work note: workspace first, then the global root; one note; fail-soft; no cap slot. */
    char *note = NULL;
    assert(snag_instructions_worknote(leaf, &note) == 0);
    assert(note == NULL); /* absent everywhere */
    assert(snag_instructions_worknote("", &note) == 0);
    assert(note == NULL);
    assert(snprintf(path, sizeof(path), "%s/WORKNOTE.md", config) > 0);
    write_file(path, "global note\n");
    assert(snag_instructions_worknote(leaf, &note) == 0);
    assert(note && strcmp(note, path) == 0); /* global-root fallback */
    free(note);
    note = NULL;
    assert(snprintf(path, sizeof(path), "%s/WORKNOTE.md", leaf) > 0);
    write_file(path, "workspace note\n");
    assert(snag_instructions_worknote(leaf, &note) == 0);
    assert(note && strcmp(note, path) == 0); /* workspace wins */
    free(note);
    note = NULL;
    assert(unlink(path) == 0);
    assert(symlink("AGENTS.md", path) == 0);
    assert(snag_instructions_worknote(leaf, &note) == 0);
    assert(note && strstr(note, "/snajpagent/WORKNOTE.md") != NULL); /* invalid candidate skipped */
    free(note);
    note = NULL;
    assert(unlink(path) == 0);

    /* Orthogonality with the 16-source cap: the note consumes no slot and survives a full set. */
    char deep[4096];
    char level[4096];
    assert(snprintf(deep, sizeof(deep), "%s", leaf) > 0);
    for (unsigned i = 1u; i <= 12u; ++i) {
        assert(snprintf(level, sizeof(level), "%s/d%u", deep, i) > 0);
        mkdir_checked(level);
        assert(snprintf(path, sizeof(path), "%s/AGENTS.md", level) > 0);
        write_file(path, "deep guidance\n");
        assert(snprintf(deep, sizeof(deep), "%s", level) > 0);
    }
    assert(snag_instructions_discover(&set, deep, error, sizeof(error)) == 0);
    assert(set.count == 16u); /* the work note is separate from discovered instructions */
    assert(snprintf(path, sizeof(path), "%s/WORKNOTE.md", deep) > 0);
    write_file(path, "deep note\n");
    assert(snag_instructions_worknote(deep, &note) == 0);
    assert(note && strcmp(note, path) == 0);
    free(note);
    note = NULL;
    snag_instructions_free(&set);
    assert(snprintf(level, sizeof(level), "%s/d13", deep) > 0);
    mkdir_checked(level);
    assert(snprintf(path, sizeof(path), "%s/AGENTS.md", level) > 0);
    write_file(path, "over\n");
    assert(snprintf(deep, sizeof(deep), "%s", level) > 0);
    assert(snag_instructions_discover(&set, deep, error, sizeof(error)) == 0);
    assert(set.count == 17u); /* discovery has no instruction-count ceiling */
    assert(snag_instructions_worknote(deep, &note) == 0);
    assert(note && strstr(note, "/snajpagent/WORKNOTE.md") != NULL);
    free(note);
    note = NULL;
    snag_instructions_free(&set);

    /* More than the former sixteen discovery sources are retained. */
    {
        struct snag_instruction_set many = {0};
        for (unsigned int i = 0u; i < 20u; ++i) {
            assert(snprintf(path, sizeof(path), "%s/many-%u", canonical, i) > 0);
            mkdir_checked(path);
            assert(snprintf(leaf, sizeof(leaf), "%s/AGENTS.md", path) > 0);
            write_file(leaf, "many\n");
            assert(snag_instructions_add_file(&many, leaf, error, sizeof(error)) == 0);
        }
        assert(many.count == 20u);
        metadata = snag_instructions_metadata_json(&many);
        assert(metadata && json_array_size(metadata) == 20u);
        assert(snag_instructions_metadata_valid(metadata, error, sizeof(error)) == 0);
        json_decref(metadata);
        snag_instructions_free(&many);
    }

    puts("test_instructions: ok");
    free(canonical);
    return 0;
}
