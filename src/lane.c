#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "lane.h"
#include "tree.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum { MAX_NAMES = 4096, MAX_JSON = 262144 };
enum stream { CHECK, ANCESTOR, RAW, MODIFIED };

enum result { KNOWN, UNSUPPORTED, LIMIT, UNSTABLE, UNAVAILABLE, BASE, NOT_LANE };

static struct {
    size_t count;
    size_t bytes;
    char head[65], base[65];
    source_hash_alg alg;
    bool recheck, raw_index, complex, raw_tree, filemode, ordered;
    source_oid tree;
    source_diff cached;
    char **dirs;
    size_t ndirs, cap;
    bool *clean;
    _Atomic size_t next;
    struct stat config;
    source_index index;
    source_diff diff;
    char path[SOURCE_PATH_MAX];
    char parent[SOURCE_PATH_MAX];
    source_repo repo;
    char *name[MAX_NAMES];
} g;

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
        ok = source_path_is_safe(p, strlen(p));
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

static enum result insert(const char *path) {
    size_t n = strlen(path);
    if (n > 4096) return LIMIT;
    if (!utf8((const unsigned char *)path)) return UNSUPPORTED;
    for (size_t i = 0; i < g.count; i++)
        if (!strcasecmp(g.name[i], path)) return strcmp(g.name[i], path) ? UNSUPPORTED : KNOWN;
    if (g.count == MAX_NAMES || (g.bytes += n + 3) > MAX_JSON) return LIMIT;
    char *name = source_arena_strndup(&g.index.arena, path, n);
    if (!name) return UNAVAILABLE;
    if (!safe(name) || alias(name)) return UNSUPPORTED;
    g.name[g.count++] = name;
    return KNOWN;
}

static enum result collect(const source_buf *buf, enum stream kind) {
    int sides = 0;
    for (size_t pos = 0; pos < buf->len;) {
        char *record = buf->data + pos;
        size_t n = strlen(record);
        if (n >= 4096 + 256) return LIMIT;
        pos += n + 1;
        if (pos > buf->len) return UNAVAILABLE;
        if (kind == CHECK) {
            if (!strncmp(record, "diff.orderfile\n", 15)) {
                g.ordered = true;
                continue;
            }
            if (!strncmp(record, "core.filemode\n", 14)) {
                int value = source_parse_git_bool(record + 14, false);
                if (value < 0) return UNSUPPORTED;
                g.filemode = value != 0;
                continue;
            }
            int key = source_word_index(record, "extensions.objectformat\nsha256\0extensions.objectformat\nsha1\0");
            if (!key) g.alg = SOURCE_HASH_SHA256;
            if (key < 0) {
                record[strcspn(record, "\n")] = 0;
                key = source_word_index(record, "extensions.relativeworktrees\0extensions.worktreeconfig\0");
                if (key < 0 && strncmp(record, "include", 7)) return UNSUPPORTED;
                if (key) g.recheck = true;
            }
        } else if (kind == RAW && !sides) {
            char *status = strrchr(record, ' ');
            if (n < 16 || !status || record[0] != ':' || record[2] != '0' || record[9] != '0')
                return UNSUPPORTED;
            sides = status[1] == 'C' || status[1] == 'R' ? 2 : 1;
        } else {
            enum result err = insert(record);
            if (err) return err;
            if (sides) sides--;
        }
    }
    return sides ? UNAVAILABLE : KNOWN;
}

static enum result run(enum stream kind, const char *const *args) {
    source_buf buf = {0};
    int status = source_run_git(NULL, args, &buf, NULL, NULL, 0);
    enum result err = collect(&buf, kind);
    source_buf_free(&buf);
    if (!status || err || (kind == CHECK && status == 1)) return err;
    if (status < 0 || status == 127 || status > 128) return UNAVAILABLE;
    return kind == ANCESTOR ? BASE : UNSUPPORTED;
}

static int cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static DIR *open_dir(char *path) {
    if (!*path) return source_opendir_at(AT_FDCWD, ".");
#ifdef O_NOFOLLOW_ANY
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
#else
    int fd = AT_FDCWD;
    for (char *p = path;;) {
        char *slash = strchr(p, '/');
        if (slash) *slash = 0;
        int sub = openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (slash) *slash = '/';
        if (fd >= 0) close(fd);
        fd = sub;
        if (fd < 0 || !slash) break;
        p = slash + 1;
    }
#endif
    if (fd < 0) return NULL;
    DIR *dir = fdopendir(fd);
    if (!dir) close(fd);
    return dir;
}

static enum result inspect(int fd, const char *name, size_t i) {
    const source_index_entry *e = &g.index.entries[i];
    struct stat st;
    if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) return UNSTABLE;
    if (!S_ISREG(st.st_mode)) return UNSUPPORTED;
    if (e->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) return KNOWN;
    if (source_index_entry_is_certifiable(e, &g.index.index_mtime) &&
        source_index_entry_matches_stat(e, &st, true, g.filemode)) {
        g.clean[i] = true;
    } else if (!g.filemode || !((st.st_mode ^ e->mode) & 0100)) {
        source_oid oid;
        if (source_hash_blob_at(fd, name, g.alg, (uint64_t)st.st_size, false, &oid)) return UNSTABLE;
        g.clean[i] = source_oid_eq(&oid, &e->oid);
    }
    return KNOWN;
}

static enum result directory(char *dir, source_buf *extra, bool indexed) {
    char path[SOURCE_PATH_MAX];
    size_t prefix = strlen(dir);
    memcpy(path, dir, prefix);
    if (prefix) path[prefix++] = '/';
    DIR *d = open_dir(dir);
    if (!d) return errno == ENOENT || errno == ENOTDIR ? KNOWN : UNSUPPORTED;
    enum result err = KNOWN;
    while (!err) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) {
            if (errno) err = UNAVAILABLE;
            break;
        }
        const char *name = ent->d_name;
        if (source_is_dot_dir(name) || (!prefix && !strcmp(name, ".git"))) continue;
        if (!strcasecmp(name, ".git")) {
            err = UNSUPPORTED;
            break;
        }
        size_t n = strlen(name) + prefix;
        if (n + 1 >= sizeof(path)) {
            err = LIMIT;
            break;
        }
        memcpy(path + prefix, name, n - prefix + 1);
        bool sub = ent->d_type == DT_DIR;
        if (ent->d_type == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW)) {
                err = UNSTABLE;
                break;
            }
            sub = S_ISDIR(st.st_mode);
        }
        if (sub) {
            path[n++] = '/';
            path[n] = 0;
        }
        if (indexed) {
            size_t i = source_index_lower_bound(&g.index, path, n);
            if (i < g.index.count) {
                const char *tracked = g.index.entries[i].path;
                if (sub && !strncmp(path, tracked, n)) continue;
                if (!sub && !strcmp(path, tracked)) {
                    err = inspect(dirfd(d), name, i);
                    continue;
                }
            }
        }
        if (source_buf_append(extra, "./", 2) || source_buf_append(extra, path, n + 1)) err = UNAVAILABLE;
    }
    closedir(d);
    return err;
}

static enum result untracked(source_buf *pending) {
    static const char *const args[] = {"check-ignore", "--no-index", "--stdin", "-z", NULL};
    enum result err = KNOWN;
    while (!err && pending->len) {
        source_buf ignored = {0}, next = {0};
        int rc = source_run_git(NULL, args, &ignored, NULL, pending->data, pending->len);
        if ((rc != 0 && rc != 1) || (ignored.len && ignored.data[ignored.len - 1])) err = UNSUPPORTED;
        size_t pos = 0;
        for (size_t i = 0; !err && i < pending->len;) {
            char *record = pending->data + i;
            size_t n = strlen(record);
            i += n + 1;
            if (pos < ignored.len && !strcmp(record, ignored.data + pos)) {
                pos += n + 1;
                continue;
            }
            if (record[n - 1] == '/') {
                record[n - 1] = 0;
                err = directory(record + 2, &next, false);
            } else err = insert(record + 2);
        }
        if (!err && pos != ignored.len) err = UNSUPPORTED;
        source_buf_free(&ignored);
        source_buf_free(pending);
        *pending = next;
    }
    return err;
}

typedef struct {
    source_buf extra;
    enum result err;
} scan;

static void *scan_dirs(void *arg) {
    scan *s = arg;
    while (!s->err) {
        size_t i = atomic_fetch_add_explicit(&g.next, 1, memory_order_relaxed);
        if (i >= g.ndirs) break;
        s->err = directory(g.dirs[i], &s->extra, true);
    }
    return NULL;
}

static enum result compare_index(void) {
    if (g.index.has_root_tree && source_oid_eq(&g.tree, &g.index.root_tree_oid)) return KNOWN;
    source_odb odb;
    if (source_odb_open(&odb, g.repo.common_dir, g.alg)) return UNSUPPORTED;
    int rc = source_tree_diff(&odb, &g.tree, g.index.has_root_tree ? &g.index.root_tree_oid : NULL,
                              &g.index, &g.cached);
    source_odb_close(&odb);
    if (rc) return UNSUPPORTED;
    size_t i = 0, j = 0, count = 0;
    while (i < g.cached.count || (!g.index.has_root_tree && j < g.index.count)) {
        if (i == g.cached.count) {
            g.raw_index = true;
            break;
        }
        source_change *c = &g.cached.items[i++];
        const source_index_entry *a = &c->before;
        if (!g.index.has_root_tree && j < g.index.count) {
            const source_index_entry *b = &g.index.entries[j];
            int order = strcmp(a->path, b->path);
            if (order > 0) {
                g.raw_index = true;
                break;
            }
            if (!order) {
                j++;
                if (a->mode == b->mode && source_oid_eq(&a->oid, &b->oid)) continue;
            }
        }
        if (!S_ISREG(a->mode) || g.complex) {
            g.raw_index = true;
            break;
        }
        g.cached.items[count++].before.path = a->path;
    }
    g.cached.count = count;
    return KNOWN;
}

static bool attributes(const char *path) {
    char name[SOURCE_PATH_MAX];
    size_t n = 0;
    for (;;) {
        if (n + sizeof(".gitattributes") > sizeof(name)) return true;
        memcpy(name, path, n);
        strcpy(name + n, ".gitattributes");
        struct stat st;
        if (!lstat(name, &st) || errno != ENOENT) return true;
        size_t i = source_index_lower_bound(&g.index, name, strlen(name));
        if (i < g.index.count && !strcmp(g.index.entries[i].path, name)) return true;
        const char *slash = strchr(path + n, '/');
        if (!slash) return false;
        n = (size_t)(slash - path) + 1;
    }
}

static enum result unstaged(void) {
    static const char *const ordered[] = {"diff", "--raw", "-z", "--no-color", "--no-renames", "--no-ext-diff",
                                          "--no-textconv", "--ignore-submodules=none", "--", NULL};
    static const char *const modified[] = {"ls-files", "--modified", "-z", NULL};
    for (size_t i = 0; i < g.index.count; i++) {
        if (g.clean[i]) continue;
        if (g.ordered) return run(RAW, ordered);
        if (g.complex || attributes(g.index.entries[i].path) ||
            source_joined_stat(g.repo.common_dir, "info/attributes", NULL, false)) return run(MODIFIED, modified);
    }
    for (size_t i = 0; i < g.index.count; i++) {
        if (g.clean[i]) continue;
        enum result err = insert(g.index.entries[i].path);
        if (err) return err;
    }
    return KNOWN;
}

static enum result scan_worktree(bool first) {
    pthread_t workers[8];
    scan scans[9] = {0};
    size_t started = 0;
    g.next = 0;
    memset(g.clean, 0, g.index.count * sizeof(*g.clean));
    while (started < 8 && g.ndirs > started && g.index.count >= 512 * started &&
           !pthread_create(&workers[started], NULL, scan_dirs, &scans[started + 1])) started++;
    enum result err = first ? compare_index() : KNOWN;
    scan_dirs(scans);
    while (started) {
        scan *s = &scans[started--];
        if (pthread_join(workers[started], NULL)) return UNAVAILABLE;
        if (!err) err = s->err;
        if (!err && s->extra.len && source_buf_append(&scans->extra, s->extra.data, s->extra.len)) err = UNAVAILABLE;
        source_buf_free(&s->extra);
    }
    if (!err) err = scans->err;
    if (!err) err = unstaged();
    if (!err) err = untracked(&scans->extra);
    source_buf_free(&scans->extra);
    return err;
}

static enum result read_set(source_buf *out, bool first) {
#define DIFF "--raw", "-z", "--no-ext-diff", "--no-textconv", "--ignore-submodules=none", "-C", "--find-copies-harder"
    static const char *const staged[] = {"diff", "--cached", "--no-color", DIFF, g.head, "--", NULL};
    static const char *const tree[] = {"diff-tree", "-r", DIFF, g.base, g.head, "--", NULL};
    enum result err = KNOWN;
    if (g.raw_tree) err = run(RAW, tree);
    else {
        for (size_t i = 0; !err && i < g.diff.count; i++)
            err = insert(g.diff.items[i].after.path);
    }
    if (err) return err;
    err = scan_worktree(first);
    if (err) return err;
    if (g.raw_index) err = run(RAW, staged);
    else {
        for (size_t i = 0; !err && i < g.cached.count; i++) err = insert(g.cached.items[i].before.path);
    }
    if (err) return err;
    qsort(g.name, g.count, sizeof(char *), cmp);
    if (source_buf_appendf(out, "{\"state\":\"known\",\"base\":\"%s\",\"head\":\"%s\",\"paths\":[", g.base, g.head) ||
        source_buf_reserve(out, g.bytes * 6 + 2)) return UNAVAILABLE;
    for (size_t i = 0; i < g.count; i++) {
        if (i) source_buf_append_ch(out, ',');
        source_json_append_escaped(out, g.name[i]);
        if (out->len + 3 > MAX_JSON) return LIMIT;
    }
    source_buf_append_str(out, "]}");
    return KNOWN;
}

static enum result check_base(const char *base, const source_oid *head) {
    source_oid oid;
    if (source_oid_from_hex(base, strlen(base), g.alg, &oid)) return BASE;
    source_oid_to_hex(&oid, g.base);
    if (strcmp(base, g.base)) return BASE;
    source_odb odb;
    if (source_odb_open(&odb, g.repo.common_dir, g.alg)) return UNSUPPORTED;
    source_obj_type type;
    bool commit = !source_odb_read_header(&odb, &oid, &type) && type == SOURCE_OBJ_COMMIT;
    enum result err = commit ? KNOWN : BASE;
    source_oid parent;
    bool has_parent = false;
    if (commit && source_refs_commit_tree(&odb, head, &g.tree, &parent, &has_parent)) err = UNSUPPORTED;
    if (!err && strcmp(base, g.head)) {
        static const char *const ancestor[] = {"merge-base", "--is-ancestor", g.base, g.head, NULL};
        if (!has_parent || !source_oid_eq(&parent, &oid) ||
            source_joined_stat(g.repo.common_dir, "shallow", NULL, false) ||
            source_joined_stat(g.repo.common_dir, "info/grafts", NULL, false)) err = run(ANCESTOR, ancestor);
        source_oid from;
        g.raw_tree = err || g.complex || source_refs_commit_tree(&odb, &oid, &from, NULL, NULL) ||
                source_tree_diff(&odb, &from, &g.tree, &g.index, &g.diff);
        for (size_t i = 0; !g.raw_tree && i < g.diff.count; i++) {
            source_change *c = &g.diff.items[i];
            g.raw_tree = !S_ISREG(c->before.mode) || (c->after.mode && !S_ISREG(c->after.mode));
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
    for (const char *p = "filter\0promisor\0extensions\0include\0splitindex\0worktree\0orderfile\0autocrlf\0attributesfile\0"; ok && *p; p += strlen(p) + 1)
        ok = !strstr(text, p);
    const char *mode = strstr(text, "filemode");
    if (mode && (strncmp(mode, "filemode = true\n", 16) || strstr(mode + 8, "filemode"))) ok = false;
    free(raw);
    return ok;
}

static bool config(int pass) {
    struct stat st;
    if (!source_joined_stat(g.repo.common_dir, "config", &st, false) || !S_ISREG(st.st_mode)) return false;
    if (pass) {
        if (!source_stat_matches(&st, &g.config, false)) return false;
        if (!g.recheck) return true;
    } else g.config = st;
    g.filemode = true;
    g.alg = SOURCE_HASH_SHA1;
    if (!pass && simple_config()) return true;
    g.complex = true;
    static const char *const keys[] = {"config", "-z", "--get-regexp",
               "^(diff\\.orderfile|filter\\.|remote\\..*\\.promisor|extensions\\.|include(if)?\\.|core\\.(splitindex|worktree|filemode))", NULL};
    return !run(CHECK, keys);
}

static bool add_dir(const char *path, size_t n) {
    if (!source_vec_grow((void **)&g.dirs, &g.cap, g.ndirs + 1, sizeof(char *), 64)) return false;
    g.dirs[g.ndirs] = source_arena_strndup(&g.index.arena, path, n);
    return g.dirs[g.ndirs++] != NULL;
}

static bool tracked(void) {
    if (source_index_read(g.path, g.alg, &g.index) || g.index.has_split_or_sparse || g.index.has_unmerged)
        return false;
    g.clean = calloc(g.index.count + 1, sizeof(bool));
    if (!g.clean || !add_dir("", 0)) return false;
    const char *prev = "";
    for (size_t i = 0; i < g.index.count; i++) {
        const source_index_entry *e = &g.index.entries[i];
        if (e->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) g.raw_index = true;
        if (!S_ISREG(e->mode) || (e->flags & SOURCE_CE_VALID) || (e->ext_flags & SOURCE_CE_EXT_SKIP_WORKTREE) ||
            !source_path_is_safe(e->path, e->path_len) || strcmp(prev, e->path) >= 0) return false;
        size_t j = 0;
        while (prev[j] == e->path[j]) j++;
        for (; j < e->path_len; j++)
            if (e->path[j] == '/' && !add_dir(e->path, j)) return false;
        prev = e->path;
    }
    return true;
}

static enum result snapshot(const char *root, const char *base, source_buf *out) {
    struct stat start, link, index, st;
    if (stat(root, &start) || chdir(root) || lstat(".git", &link) || !S_ISREG(link.st_mode) ||
        source_repo_discover(NULL, &g.repo) || !getcwd(g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        !source_resolve_admin_wt_root(g.repo.git_dir, 7, g.path, sizeof(g.path)) || strcmp(g.path, g.repo.top_level) ||
        source_path_dirname(g.repo.git_dir, g.path, sizeof(g.path)) ||
        source_path_join(g.parent, sizeof(g.parent), g.repo.common_dir, "worktrees") || strcmp(g.path, g.parent)) return NOT_LANE;
    if (source_path_join(g.path, sizeof(g.path), g.repo.git_dir, "index") ||
        lstat(g.path, &index) || !S_ISREG(index.st_mode)) return UNAVAILABLE;
    source_oid first;
    enum result err = KNOWN;
    for (int pass = 0;; pass++) {
        source_oid head;
        if (!config(pass) || source_refs_read_head(g.repo.git_dir, g.repo.common_dir, g.alg, &head, NULL, 0))
            return pass ? UNSTABLE : UNSUPPORTED;
        if (!pass) {
            first = head;
            source_oid_to_hex(&head, g.head);
            err = check_base(base, &head);
            if (err) return err;
        }
        if (!source_oid_eq(&first, &head) || stat(g.repo.top_level, &st) || st.st_dev != start.st_dev ||
            st.st_ino != start.st_ino || lstat(".git", &st) || !source_stat_matches(&link, &st, false) ||
            lstat(g.path, &st) || !source_stat_matches(&index, &st, false)) return UNSTABLE;
        if (err || pass == 2) return err;
        source_buf next = {0};
        err = pass || tracked() ? read_set(pass ? &next : out, !pass) : UNSUPPORTED;
        g.bytes = g.count = 0;
        if (pass && (err || strcmp(out->data, next.data))) err = UNSTABLE;
        source_buf_free(&next);
    }
}

extern char **environ;

int source_cmd_lane(const char *root, const char *base) {
    static char *const env[] = {
        "PATH=/usr/bin:/bin", "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null",
        "GIT_OPTIONAL_LOCKS=0", "GIT_CONFIG_PARAMETERS='core.hooksPath=/dev/null' "
        "'diff.autoRefreshIndex=false' 'core.fsmonitor=false' 'diff.external=' 'core.untrackedCache=false'",
        "GIT_NO_LAZY_FETCH=1", "GIT_ALLOW_PROTOCOL=", "GIT_NO_REPLACE_OBJECTS=1", NULL};
    environ = (char **)env;
    close(2);
    source_buf out = {0};
    enum result err = open("/dev/null", O_RDWR) == 2 && dup2(2, 0) == 0 ? snapshot(root, base, &out) : UNAVAILABLE;
    free(g.clean);
    free(g.dirs);
    source_index_free(&g.index);
    source_diff_free(&g.cached);
    source_diff_free(&g.diff);
    static const char reasons[][12] = {"", "unsupported", "limit", "unstable", "unavailable", "base", "not_lane"};
    printf(err ? "{\"state\":\"unknown\",\"reason\":\"%s\"}\n" : "%s\n", err ? reasons[err] : out.data);
    source_buf_free(&out);
    return err ? 2 : 0;
}
