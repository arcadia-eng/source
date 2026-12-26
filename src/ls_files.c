#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "config.h"
#include "util.h"
#include "worktree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *path;
    size_t len;
    bool seen;
} Spec;

static __attribute__((noinline)) bool matches(Spec *specs, const char *name) {
    bool match = !specs->path;
    for (Spec *s = specs; s->path; s++) {
        size_t n = s->len;
        if (!n || (!strncmp(name, s->path, n) && (!name[n] || name[n] == '/' || s->path[n - 1] == '/')))
            match = s->seen = true;
    }
    return match;
}

static SOURCE_COLD __attribute__((noinline)) Spec *parse_specs(char **paths, bool separator) {
    size_t count = 0;
    while (paths[count]) count++;
    Spec *specs = calloc(count + 1, sizeof(*specs));
    if (!specs) return NULL;
    Spec *next = specs;
    for (char **arg = paths; *arg; arg++, next++) {
        const char *p = *arg;
        if (!*p || *p == ':' || (!separator && *p == '-') || strpbrk(p, "*?[\\")) goto fail;
        while (!strncmp(p, "./", 2)) p += 2;
        if (!strcmp(p, ".")) p++;
        if (*p && !source_path_is_safe(p, source_path_trim_len(p))) goto fail;
        next->path = p;
        next->len = strlen(p);
    }
    return specs;
fail:
    free(specs);
    return NULL;
}

SOURCE_COLD __attribute__((noinline)) int source_cmd_ls_files(char **argv) {
    enum { STAGE = 1, CACHED = 2, FULL = 4, ERROR = 8, SEPARATOR = 16, ZERO = 32 };
    unsigned flags = 0;
    char **paths = argv + 1;
    while (*paths && **paths == '-') {
        const char *opt = *paths++;
        if (opt[1] == '-') {
            int k = source_word_index(opt, "--stage\0--cached\0--full-name\0--error-unmatch\0--\0");
            if (k < 0) return -1;
            flags |= 1u << k;
            if (flags & SEPARATOR) break;
        } else {
            if (!opt[1]) return -1;
            while (*++opt) {
                if (*opt == 's') flags |= STAGE;
                else if (*opt == 'z') flags |= ZERO;
                else if (*opt != 'c') return -1;
            }
        }
    }
    char end = flags & ZERO ? 0 : '\n';
    source_repo repo;
    source_config cfg;
    source_config_extra extra;
    char file[SOURCE_PATH_MAX], cwd[SOURCE_PATH_MAX];
    if (source_repo_env() || !source_safe_config_keys(false) ||
        source_env_any("GIT_INDEX_FILE\0GIT_CONFIG_PARAMETERS\0GIT_ICASE_PATHSPECS\0GIT_GLOB_PATHSPECS\0") ||
        source_repo_discover(NULL, &repo) || repo.is_bare || !getcwd(cwd, sizeof(cwd)) ||
        source_config_load(repo.git_dir, repo.common_dir, repo.top_level, NULL, &cfg, &extra) ||
        extra.has_invalid_config || extra.has_worktree || cfg.has_reftable || extra.has_onbranch_include || cfg.sparse_checkout ||
        source_path_join(file, sizeof(file), repo.git_dir, "index"))
        return -1;
    char *prefix = cwd + strlen(repo.top_level);
    if (*prefix == '/') prefix++;
    size_t skip = strlen(prefix);
    if (skip) prefix[skip++] = '/';
    Spec *specs = parse_specs(paths, flags & SEPARATOR);
    if (!specs) return -1;
    int result = -1;
    source_index idx;
    int rc = source_index_read(file, cfg.hash_alg, &idx);
    source_buf out = {0};
    if ((rc && rc != SOURCE_ERR_NOTFOUND) || idx.has_split_or_sparse) goto done;
    const source_index_entry *e = idx.entries;
    for (size_t left = idx.count; left; left--, e++) {
        if (strncmp(e->path, prefix, skip) || !matches(specs, e->path + skip)) continue;
        if (flags & STAGE) {
            char hex[SOURCE_OID_MAX_HEXSZ + 1];
            source_oid_to_hex(&e->oid, hex);
            if (source_buf_appendf(&out, "%06o %s %u\t", e->mode, hex, (e->flags & SOURCE_CE_STAGEMASK) >> 12))
                goto done;
        }
        if (!source_append_path(&out, e->path + (flags & FULL ? 0 : skip), end, cfg.quote_path)) goto done;
    }
    result = 0;
    if (flags & ERROR) {
        for (size_t i = 0; paths[i]; i++) {
            if (specs[i].seen) continue;
            fprintf(stderr, "error: pathspec '%s' did not match any file(s) known to git\n", paths[i]);
            result = 1;
        }
        if (result) fputs("Did you forget to 'git add'?\n", stderr);
    }
    if (source_write_all(STDOUT_FILENO, out.data, out.len)) result = 1;
done:
    source_buf_free(&out);
    source_index_free(&idx);
    free(specs);
    return result;
}
