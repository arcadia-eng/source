#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "lane.h"
#include "tree.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum { MAX_NAMES = 4096, MAX_JSON = 262144 };
enum stream { CHECK, ANCESTOR, RAW, STATUS, ALIAS };

static struct {
    size_t count;
    size_t bytes;
    source_arena arena;
    char head[65];
    source_hash_alg alg;
    bool fold, recheck, staged, complex, raw;
    struct stat config;
    source_index index;
    source_diff diff;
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

static bool alias(const char *path) {
    for (size_t i = 0; i < g.index.count; i++) {
        const char *tracked = g.index.entries[i].path;
        if (!strcasecmp(tracked, path) && strcmp(tracked, path)) return true;
    }
    return false;
}

static const char *insert(char *path) {
    size_t n = strlen(path);
    if (n > 4096) return limit;
    if (!utf8((unsigned char *)path)) return unsupported;
    for (size_t i = 0; i < g.count; i++)
        if (!strcasecmp(g.name[i], path)) return strcmp(g.name[i], path) ? unsupported : NULL;
    if (g.count == MAX_NAMES || (g.bytes += n + 3) > MAX_JSON) return limit;
    if (!safe(path) || alias(path)) return unsupported;
    char *name = source_arena_strndup(&g.arena, path, n);
    if (!name) return unavailable;
    g.name[g.count++] = name;
    return NULL;
}

static const char *collect(const source_buf *buf, enum stream kind) {
    int sides = 0;
    for (size_t pos = 0; pos < buf->len;) {
        char *record = buf->data + pos;
        size_t n = strlen(record);
        if (n >= 4096 + 256) return limit;
        pos += n + 1;
        if (pos > buf->len) return unavailable;
        if (kind == CHECK) {
            int key = source_word_index(record, "extensions.objectformat\nsha256\0extensions.objectformat\nsha1\0");
            if (!key) g.alg = SOURCE_HASH_SHA256;
            if (key < 0) {
                record[strcspn(record, "\n")] = 0;
                key = source_word_index(record, "extensions.relativeworktrees\0extensions.worktreeconfig\0");
                if (key < 0 && strncmp(record, "include", 7)) return unsupported;
                if (key) g.recheck = true;
            }
        } else if (kind == ALIAS) {
            if (alias(record)) return unsupported;
        } else if (kind == RAW && !sides) {
            char *status = strrchr(record, ' ');
            if (n < 16 || !status || record[0] != ':' || record[2] != '0' || record[9] != '0')
                return unsupported;
            sides = status[1] == 'C' || status[1] == 'R' ? 2 : 1;
        } else {
            char *path = record;
            if (kind == STATUS) {
                if (n < 4 || path[2] != ' ') return unsupported;
                if (*path != ' ' && *path != '?' && (*path != 'M' || g.complex)) g.staged = true;
                path += 3;
            }
            const char *err = insert(path);
            if (err) return err;
            if (sides) sides--;
        }
    }
    return sides ? unavailable : NULL;
}

static const char *run(enum stream kind, const char *const *args) {
    source_buf buf = {0};
    int status = source_run_git(NULL, args, &buf, NULL, NULL, 0);
    const char *err = collect(&buf, kind);
    source_buf_free(&buf);
    if (!status || err || (kind == CHECK && status == 1)) return err;
    if (status < 0 || status == 127 || status > 128) return unavailable;
    return kind == ANCESTOR ? bad_base : unsupported;
}

static int cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void *scan_aliases(void *arg) {
    (void)arg;
    static const char *const aliases[] = {"-c", "core.ignorecase=false", "ls-files", "-o", "-z", "--exclude-standard", NULL};
    return (void *)run(ALIAS, aliases);
}

static const char *read_set(const char *base, source_buf *out) {
#define DIFF "--raw", "-z", "--no-ext-diff", "--no-textconv", "--ignore-submodules=none", "-C", "--find-copies-harder"
    static const char *const status[] = {"status", "--porcelain=v1", "--no-renames", "-z", "--untracked-files=all",
                                         "--ignored=no", "--ignore-submodules=none", NULL};
    static const char *const staged[] = {"diff-index", "--cached", DIFF, g.head, "--", NULL};
    const char *tree[] = {"diff-tree", "-r", DIFF, base, g.head, "--", NULL};
    const char *err = NULL;
    if (g.raw) err = run(RAW, tree);
    else {
        for (size_t i = 0; !err && i < g.diff.count; i++)
            err = insert((char *)g.diff.items[i].after.path);
    }
    if (err) return err;
    pthread_t scan;
    bool fold = g.fold;
    if (fold && pthread_create(&scan, NULL, scan_aliases, NULL)) return unavailable;
    err = run(STATUS, status);
    if (!err && g.staged) err = run(RAW, staged);
    if (fold) {
        void *result;
        if (pthread_join(scan, &result)) return unavailable;
        if (!err) err = result;
    }
    if (err) return err;
    qsort(g.name, g.count, sizeof(char *), cmp);
    if (source_buf_appendf(out, "{\"state\":\"known\",\"base\":\"%s\",\"head\":\"%s\",\"paths\":[", base, g.head) ||
        source_buf_reserve(out, g.bytes * 6 + 2)) return unavailable;
    for (size_t i = 0; i < g.count; i++) {
        if (i) source_buf_append_ch(out, ',');
        source_json_append_escaped(out, g.name[i]);
        if (out->len + 3 > MAX_JSON) return limit;
    }
    source_buf_append_str(out, "]}");
    return NULL;
}

static const char *check_base(const char *base, const source_oid *head) {
    source_oid oid;
    size_t n = strspn(base, "0123456789abcdef");
    if (base[n] || source_oid_from_hex(base, n, g.alg, &oid))
        return bad_base;
    source_odb odb;
    if (source_odb_open(&odb, g.repo.common_dir, g.alg)) return unsupported;
    source_obj_type type;
    bool commit = !source_odb_read_header(&odb, &oid, &type) && type == SOURCE_OBJ_COMMIT;
    const char *err = commit ? NULL : bad_base;
    if (commit && strcmp(base, g.head)) {
        err = run(ANCESTOR, (const char *[]){"merge-base", "--is-ancestor", base, g.head, NULL});
        source_oid from, to;
        g.raw = err || g.complex || source_refs_commit_tree(&odb, head, &to, NULL, NULL) ||
                source_refs_commit_tree(&odb, &oid, &from, NULL, NULL) ||
                source_tree_diff(&odb, &from, &to, &g.index, &g.diff);
        for (size_t i = 0; !g.raw && i < g.diff.count; i++) {
            source_change *c = &g.diff.items[i];
            g.raw = !S_ISREG(c->before.mode) || (c->after.mode && !S_ISREG(c->after.mode));
        }
    }
    source_odb_close(&odb);
    return err;
}

static bool simple_config(void) {
    uint8_t *raw;
    size_t n;
    if (source_read_joined_file(g.repo.common_dir, "config", &raw, &n)) return false;
    char *text = (char *)raw;
    source_ascii_tolower_buf(text, n);
    bool ok = strlen(text) == n;
    for (const char *p = "filter\0promisor\0extensions\0include\0splitindex\0worktree\0orderfile\0"; ok && *p; p += strlen(p) + 1)
        ok = !strstr(text, p);
    g.fold = strstr(text, "ignorecase") != NULL;
    free(raw);
    return ok;
}

static const char *config(int pass) {
    struct stat st;
    if (!source_joined_stat(g.repo.common_dir, "config", &st, false) || !S_ISREG(st.st_mode)) return unsupported;
    if (pass) {
        if (!source_stat_matches(&st, &g.config, false)) return unstable;
        if (!g.recheck) return NULL;
    } else g.config = st;
    g.alg = SOURCE_HASH_SHA1;
    if (!pass && simple_config()) return NULL;
    g.complex = true;
    g.fold = true;
    static const char *const keys[] = {"config", "-z", "--get-regexp",
               "^(filter\\.|remote\\..*\\.promisor|extensions\\.|include(if)?\\.|core\\.(splitindex|worktree))", NULL};
    return run(CHECK, keys);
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
            err = check_base(base, &head);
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

extern char **environ;

int source_cmd_lane(const char *root, const char *base) {
    static char *const env[] = {
        "PATH=/usr/bin:/bin", "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null",
        "GIT_OPTIONAL_LOCKS=0", "GIT_CONFIG_PARAMETERS='core.hooksPath=/dev/null' "
        "'core.fsmonitor=false' 'diff.external=' 'core.untrackedCache=false'",
        "GIT_NO_LAZY_FETCH=1", "GIT_ALLOW_PROTOCOL=", "GIT_NO_REPLACE_OBJECTS=1", NULL};
    environ = (char **)env;
    close(2);
    source_buf out = {0};
    const char *err = open("/dev/null", O_RDWR) == 2 && dup2(2, 0) == 0 ? snapshot(root, base, &out) : unavailable;
    source_diff_free(&g.diff);
    printf(err ? "{\"state\":\"unknown\",\"reason\":\"%s\"}\n" : "%s\n", err ? err : out.data);
    source_buf_free(&out);
    return err ? 2 : 0;
}
