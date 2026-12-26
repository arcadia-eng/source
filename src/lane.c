#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "lane.h"
#include "index.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_NAMES = 4096, MAX_JSON = 262144 };
enum stream { CHECK, ANCESTOR, RAW, STATUS, ALIAS };

static struct {
    size_t count;
    size_t bytes;
    source_arena arena;
    const char *args[20];
    char head[65];
    source_hash_alg alg;
    bool fold, recheck, staged;
    struct stat config;
    source_index index;
    char io[4096];
    char record[4096 + 256];
    char path[SOURCE_PATH_MAX];
    char parent[SOURCE_PATH_MAX];
    source_repo repo;
    char *name[MAX_NAMES];
} g;

static const char unsupported[] = "unsupported", limit[] = "limit", unstable[] = "unstable";
static const char unavailable[] = "unavailable", bad_base[] = "base";

static bool utf8(const unsigned char *p) {
    while (*p) {
        unsigned c = *p++;
        if (c < 128) continue;
        if (c < 194 || c > 244 || (c == 224 && *p < 160) || (c == 237 && *p >= 160) ||
            (c == 240 && *p < 144) || (c == 244 && *p >= 144)) return false;
        for (int n = 1 + (c >= 224) + (c >= 240); n; n--)
            if ((*p++ & 192) != 128) return false;
    }
    return true;
}

static bool safe(char *path) {
    int fd = AT_FDCWD;
    bool ok = true;
    for (char *p = path; ok;) {
        char *slash = strchr(p, '/');
        if (slash) *slash = 0;
        ok = *p && !source_is_dot_dir(p) && strcasecmp(p, ".git");
        if (ok && fd != -1) {
            struct stat st;
            int sub = -1;
            if (fstatat(fd, p, &st, AT_SYMLINK_NOFOLLOW)) ok = errno == ENOENT;
            else if (S_ISDIR(st.st_mode)) {
                sub = openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
                ok = sub >= 0 && fstatat(sub, ".git", &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
            } else ok = S_ISREG(st.st_mode) && st.st_nlink == 1;
            if (fd >= 0) close(fd);
            fd = sub;
        }
        if (!slash) break;
        *slash = '/';
        p = slash + 1;
    }
    if (fd >= 0) close(fd);
    return ok;
}

static const char *insert(char *path) {
    size_t n = strlen(path);
    if (n > 4096) return limit;
    if (!utf8((unsigned char *)path)) return unsupported;
    for (size_t i = 0; i < g.count; i++)
        if (!strcasecmp(g.name[i], path)) return strcmp(g.name[i], path) ? unsupported : NULL;
    if (g.count == MAX_NAMES || (g.bytes += n + 3) > MAX_JSON) return limit;
    if (!safe(path)) return unsupported;
    char *name = source_arena_strndup(&g.arena, path, n);
    if (!name) return unavailable;
    g.name[g.count++] = name;
    return NULL;
}

static bool alias(const char *path) {
    for (size_t i = 0; i < g.index.count; i++) {
        const char *tracked = g.index.entries[i].path;
        if (!strcasecmp(tracked, path) && strcmp(tracked, path)) return true;
    }
    return false;
}

static const char *collect(int fd, enum stream kind) {
    size_t n = 0, pos = 0, len = 0;
    int sides = 0;
    for (;;) {
        if (pos == len) {
            ssize_t got = read(fd, g.io, sizeof(g.io));
            if (got < 0) {
                if (errno == EINTR) continue;
                return unavailable;
            }
            if (!got) return n || sides ? unavailable : NULL;
            pos = 0;
            len = (size_t)got;
        }
        char c = g.io[pos++];
        if (c) {
            if (n == sizeof(g.record) - 1) return limit;
            g.record[n++] = c;
            continue;
        }
        g.record[n] = 0;
        if (kind == CHECK) {
            char *value = strchr(g.record, '\n');
            if (value) *value++ = 0;
            int key = source_word_index(g.record, "core.ignorecase\0extensions.objectformat\0"
                                                "extensions.worktreeconfig\0extensions.relativeworktrees\0");
            if (!key) {
                g.fold = !value || source_parse_git_bool(value, true) != 0;
            } else if (key == 1) {
                int alg = value ? source_word_index(value, "sha1\0sha256\0") : -1;
                if (alg < 0) return unsupported;
                if (alg) g.alg = SOURCE_HASH_SHA256;
            } else if (key == 2 || !strncmp(g.record, "include", 7)) {
                g.recheck = true;
            } else if (key < 0) return unsupported;
        } else if (kind == ALIAS) {
            if (alias(g.record)) return unsupported;
        } else if (kind == RAW && !sides) {
            char *status = strrchr(g.record, ' ');
            if (n < 16 || !status || g.record[0] != ':' || g.record[2] != '0' || g.record[9] != '0')
                return unsupported;
            sides = status[1] == 'C' || status[1] == 'R' ? 2 : 1;
        } else {
            char *path = g.record;
            if (kind == STATUS) {
                if (n < 4 || path[2] != ' ') return unsupported;
                if (*path != ' ' && *path != '?') g.staged = true;
                path += 3;
            }
            const char *err = insert(path);
            if (err) return err;
            if (sides) sides--;
        }
        n = 0;
    }
}

static const char *run(enum stream kind, const char *spec, const char *a, const char *b) {
    static char *const env[] = {
        "PATH=/usr/bin:/bin", "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null",
        "GIT_OPTIONAL_LOCKS=0", "GIT_CONFIG_PARAMETERS='core.hooksPath=/dev/null' "
        "'core.fsmonitor=false' 'diff.external=' 'core.untrackedCache=false'",
        "GIT_NO_LAZY_FETCH=1", "GIT_ALLOW_PROTOCOL=", "GIT_NO_REPLACE_OBJECTS=1", NULL};
    size_t argc = 0;
    g.args[argc++] = "git";
    for (const char *p = spec; *p; p += strlen(p) + 1) g.args[argc++] = p;
    if (a) g.args[argc++] = a;
    if (b) g.args[argc++] = b;
    if (kind == RAW) g.args[argc++] = "--";
    g.args[argc] = NULL;
    int pipefd[2];
    if (pipe(pipefd)) return unavailable;
    pid_t pid = fork();
    if (!pid) {
        close(pipefd[0]);
        if (dup2(pipefd[1], 1) < 0) _exit(127);
        close(pipefd[1]);
        execve("/usr/bin/git", (char *const *)g.args, env);
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) { close(pipefd[0]); return unavailable; }
    const char *err = collect(pipefd[0], kind);
    close(pipefd[0]);
    int status;
    pid_t done;
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    if (done != pid) return unavailable;
    if (err) return err;
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 127) return unavailable;
    if (kind == CHECK && WEXITSTATUS(status) == 1) return NULL;
    if (WEXITSTATUS(status)) return kind == ANCESTOR ? bad_base : unsupported;
    return NULL;
}

static int cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static const char *read_set(const char *base, source_buf *out) {
#define DIFF "\0--raw\0-z\0--no-ext-diff\0--no-textconv\0--ignore-submodules=none\0-C\0--find-copies-harder\0"
    const char *err = !strcmp(base, g.head) ? NULL : run(RAW, "diff-tree\0-r" DIFF, base, g.head);
    if (!err) err = run(STATUS, "status\0--porcelain=v1\0--no-renames\0-z\0--untracked-files=all\0--ignored=no\0--ignore-submodules=none\0", NULL, NULL);
    if (!err && g.staged) err = run(RAW, "diff-index\0--cached" DIFF, g.head, NULL);
    if (!err && g.fold) err = run(ALIAS, "-c\0core.ignorecase=false\0ls-files\0-o\0-z\0--exclude-standard\0", NULL, NULL);
    for (size_t i = 0; !err && i < g.count; i++)
        if (alias(g.name[i])) err = unsupported;
    if (err) return err;
    qsort(g.name, g.count, sizeof(char *), cmp);
    if (source_buf_appendf(out, "{\"state\":\"known\",\"base\":\"%s\",\"head\":\"%s\",\"paths\":[", base, g.head) ||
        source_buf_reserve(out, g.bytes * 6)) return unavailable;
    for (size_t i = 0; i < g.count; i++) {
        if (i && source_buf_append_ch(out, ',')) return unavailable;
        source_json_append_escaped(out, g.name[i]);
        if (out->len + 3 > MAX_JSON) return limit;
    }
    return source_buf_append_str(out, "]}") ? unavailable : NULL;
}

static const char *check_base(const char *base) {
    source_oid oid;
    if (base[strspn(base, "0123456789abcdef")] || source_oid_from_hex(base, strlen(base), g.alg, &oid))
        return bad_base;
    source_odb odb;
    if (source_odb_open(&odb, g.repo.common_dir, g.alg)) return unsupported;
    source_obj_type type;
    bool commit = !source_odb_read_header(&odb, &oid, &type) && type == SOURCE_OBJ_COMMIT;
    source_odb_close(&odb);
    if (!commit) return bad_base;
    return !strcmp(base, g.head) ? NULL : run(ANCESTOR, "merge-base\0--is-ancestor\0", base, g.head);
}

static const char *config(int pass) {
    struct stat st;
    if (!source_joined_stat(g.repo.common_dir, "config", &st, false) || !S_ISREG(st.st_mode)) return unsupported;
    if (pass) {
        if (!source_stat_matches(&st, &g.config, false)) return unstable;
        if (!g.recheck) return NULL;
    } else g.config = st;
    g.alg = SOURCE_HASH_SHA1;
    g.fold = false;
    return run(CHECK, "config\0-z\0--get-regexp\0"
               "^(filter\\.|remote\\..*\\.promisor|extensions\\.|include(if)?\\.|core\\.(ignorecase|splitindex|worktree))\0", NULL, NULL);
}

static bool tracked(void) {
    if (source_index_read(g.path, g.alg, &g.index) || g.index.has_split_or_sparse || g.index.has_unmerged)
        return false;
    for (size_t i = 0; i < g.index.count; i++) {
        const source_index_entry *e = &g.index.entries[i];
        if (e->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) g.staged = true;
        if (!S_ISREG(e->mode) || (e->flags & SOURCE_CE_VALID) || (e->ext_flags & SOURCE_CE_EXT_SKIP_WORKTREE))
            return false;
    }
    return true;
}

static const char *snapshot(const char *root, const char *base, source_buf *out) {
    struct stat start, link, index, st;
    if (stat(root, &start) || chdir(root) || lstat(".git", &link) || !S_ISREG(link.st_mode) ||
        source_repo_discover(NULL, &g.repo) || !getcwd(g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        !source_resolve_admin_wt_root(g.repo.git_dir, 7, g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        source_path_dirname(g.repo.git_dir, g.path, sizeof(g.path)) ||
        source_path_join(g.parent, sizeof(g.parent), g.repo.common_dir, "worktrees") || strcmp(g.path, g.parent)) return "not_lane";
    if (source_path_join(g.path, sizeof(g.path), g.repo.git_dir, "index") ||
        lstat(g.path, &index) || !S_ISREG(index.st_mode)) return unavailable;
    source_oid first;
    for (int pass = 0; pass <= 2; pass++) {
        const char *err = config(pass);
        source_oid head;
        if (err || source_refs_read_head(g.repo.git_dir, g.repo.common_dir, g.alg, &head, NULL, 0))
            return pass ? unstable : unsupported;
        if (!pass) {
            first = head;
            source_oid_to_hex(&head, g.head);
            err = check_base(base);
            if (err) return err;
        }
        if (!source_oid_eq(&first, &head) || stat(g.repo.top_level, &st) || st.st_dev != start.st_dev ||
            st.st_ino != start.st_ino || lstat(".git", &st) || !source_stat_matches(&link, &st, false) ||
            lstat(g.path, &st) || !source_stat_matches(&index, &st, false)) return unstable;
        if (pass == 2) break;
        source_buf next = {0};
        err = tracked() ? read_set(base, pass ? &next : out) : unsupported;
        source_index_free(&g.index);
        source_arena_free(&g.arena);
        g.bytes = g.count = 0;
        if (pass && (err || strcmp(out->data, next.data))) err = unstable;
        source_buf_free(&next);
        if (err) return err;
    }
    return NULL;
}

int source_cmd_lane(const char *root, const char *base) {
    close(2);
    source_buf out = {0};
    const char *err = open("/dev/null", O_RDWR) == 2 && dup2(2, 0) == 0 &&
        !unsetenv("GIT_OBJECT_DIRECTORY") && !unsetenv("GIT_ALTERNATE_OBJECT_DIRECTORIES") &&
        !setenv("GIT_NO_REPLACE_OBJECTS", "1", 1) ? snapshot(root, base, &out) : unavailable;
    printf(err ? "{\"state\":\"unknown\",\"reason\":\"%s\"}\n" : "%s\n", err ? err : out.data);
    source_buf_free(&out);
    return err ? 2 : 0;
}
