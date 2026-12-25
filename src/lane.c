#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "lane.h"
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
enum stream { HEAD, TYPE, CHECK, TRACKED, RAW, STATUS };

static struct {
    size_t count;
    size_t bytes;
    source_arena arena;
    const char *args[20];
    char head[65];
    char first[65];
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
        if (c != (kind <= TYPE ? '\n' : 0)) {
            if (n == sizeof(g.record) - 1) return limit;
            g.record[n++] = c;
            continue;
        }
        g.record[n] = 0;
        if (kind == CHECK) {
            bool allow = false;
            for (const char *q = "extensions.objectformat\0extensions.worktreeconfig\0extensions.relativeworktrees\0";
                 *q; q += strlen(q) + 1)
                allow |= !strcmp(g.record, q);
            if (!allow) return unsupported;
        } else if (kind == HEAD) {
            if (n != 40 && n != 64) return unsupported;
            memcpy(g.head, g.record, n + 1);
        } else if (kind == TYPE) {
            if (strcmp(g.record, "commit")) return bad_base;
        } else if (kind == TRACKED) {
            char *tab = strchr(g.record, '\t');
            if (strncmp(g.record, "H 100", 5) || !tab) return unsupported;
            for (size_t i = 0; i < g.count; i++)
                if (!strcasecmp(g.name[i], tab + 1) && strcmp(g.name[i], tab + 1)) return unsupported;
        } else if (kind == RAW && !sides) {
            char *status = strrchr(g.record, ' ');
            if (n < 16 || !status || g.record[0] != ':' || g.record[2] != '0' || g.record[9] != '0')
                return unsupported;
            sides = status[1] == 'C' || status[1] == 'R' ? 2 : 1;
        } else {
            if (kind == STATUS && (n < 4 || g.record[2] != ' ')) return unsupported;
            const char *err = insert(g.record + (kind == STATUS ? 3 : 0));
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
        "'core.fsmonitor=false' 'diff.external=' 'core.untrackedCache=false' 'core.ignoreCase=false'",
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
    const char *err = collect(pipefd[0], kind);
    close(pipefd[0]);
    int status;
    pid_t done = -1;
    if (pid > 0) do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    if (done != pid) return unavailable;
    if (err) return err;
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 127) return unavailable;
    if (kind == CHECK && WEXITSTATUS(status) == 1) return NULL;
    if (WEXITSTATUS(status)) return kind == TYPE ? bad_base : unsupported;
    return NULL;
}

static int cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static const char *read_set(const char *base, source_buf *out) {
#define DIFF "\0--raw\0-z\0--no-ext-diff\0--no-textconv\0--ignore-submodules=none\0-C\0--find-copies-harder\0"
    const char *err = run(RAW, "diff-tree\0-r" DIFF, base, g.head);
    if (!err) err = run(RAW, "diff-index\0--cached" DIFF, g.head, NULL);
    if (!err) err = run(STATUS, "status\0--porcelain=v1\0--no-renames\0-z\0--untracked-files=all\0--ignored=no\0--ignore-submodules=all\0", NULL, NULL);
    if (!err) err = run(TRACKED, "ls-files\0-v\0--stage\0-z\0", NULL, NULL);
    if (err) return err;
    qsort(g.name, g.count, sizeof(char *), cmp);
    if (source_buf_appendf(out, "{\"state\":\"known\",\"base\":\"%s\",\"head\":\"%s\",\"paths\":[", base, g.head)) return unavailable;
    for (size_t i = 0; i < g.count; i++) {
        if (i && source_buf_append_ch(out, ',')) return unavailable;
        source_json_append_escaped(out, g.name[i]);
        if (out->len + 3 > MAX_JSON) return limit;
    }
    return source_buf_append_str(out, "]}") ? unavailable : NULL;
}

static const char *snapshot(const char *root, const char *base, source_buf *out) {
    struct stat start, index, st;
    if (stat(root, &start) || chdir(root) || lstat(".git", &st) || !S_ISREG(st.st_mode) ||
        source_repo_discover(NULL, &g.repo) || !getcwd(g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        !source_resolve_admin_wt_root(g.repo.git_dir, 7, g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        source_path_dirname(g.repo.git_dir, g.path, sizeof(g.path)) ||
        source_path_join(g.parent, sizeof(g.parent), g.repo.common_dir, "worktrees") || strcmp(g.path, g.parent)) return "not_lane";
    if (!source_joined_stat(g.repo.git_dir, "index", &index, false) || !S_ISREG(index.st_mode)) return unavailable;
    g.first[0] = 0;
    for (int pass = 0; pass <= 2; pass++) {
        g.head[0] = 0;
        const char *err = run(CHECK, "config\0-z\0--name-only\0--get-regexp\0^(filter\\.|remote\\..*\\.promisor|extensions\\.|core\\.(splitindex|worktree))\0", NULL, NULL);
        if (!err) err = run(HEAD, "rev-parse\0--verify\0HEAD\0", NULL, NULL);
        if (err || !*g.head) return pass ? unstable : unsupported;
        if (!pass) {
            strcpy(g.first, g.head);
            if (strlen(base) != strlen(g.head) || base[strspn(base, "0123456789abcdef")]) return bad_base;
            err = run(TYPE, "cat-file\0-t\0", base, NULL);
            if (!err) err = run(TYPE, "merge-base\0--is-ancestor\0", base, g.head);
            if (err) return err;
        }
        if (strcmp(g.first, g.head) || stat(g.repo.top_level, &st) || st.st_dev != start.st_dev || st.st_ino != start.st_ino ||
            !source_joined_stat(g.repo.git_dir, "index", &st, false) || st.st_dev != index.st_dev ||
            st.st_ino != index.st_ino || st.st_size != index.st_size ||
#ifdef __APPLE__
            memcmp(&st.st_mtimespec, &index.st_mtimespec, sizeof(struct timespec)) ||
            memcmp(&st.st_ctimespec, &index.st_ctimespec, sizeof(struct timespec))
#else
            memcmp(&st.st_mtim, &index.st_mtim, sizeof(struct timespec)) ||
            memcmp(&st.st_ctim, &index.st_ctim, sizeof(struct timespec))
#endif
        ) return unstable;
        if (pass == 2) break;
        source_buf next = {0};
        err = read_set(base, pass ? &next : out);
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
    const char *err = open("/dev/null", O_RDWR) == 2 && dup2(2, 0) == 0 ? snapshot(root, base, &out) : unavailable;
    printf(err ? "{\"state\":\"unknown\",\"reason\":\"%s\"}\n" : "%s\n", err ? err : out.data);
    source_buf_free(&out);
    return err ? 2 : 0;
}
