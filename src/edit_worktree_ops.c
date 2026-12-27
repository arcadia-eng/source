#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif

#include "edit.h"
#include "config.h"
#include "refs.h"
#include "tree.h"
#include "util.h"
#include "worktree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *path;
    bool directory, matched;
} operand;

typedef struct {
    const char *path, *to;
    source_index_entry *entry, *replace;
    const char *group;
    size_t order;
    bool directory, display_only, hidden;
} change;

typedef struct {
    enum { RM, MV, CLEAN } command;
    bool force, dry, quiet, json, recursive, cached, ignore_unmatch, skip, verbose, all, ignored;
    operand *args;
    size_t nargs;
    change *changes;
    size_t count, cap;
    source_repo repo;
    source_config cfg;
    source_index index;
    const char **keys;
    source_arena arena;
} operation;

static int parse(operation *op, int argc, char **argv) {
    op->command = !strcmp(*argv, "rm") ? RM : !strcmp(*argv, "mv") ? MV : CLEAN;
    op->args = calloc((size_t)argc, sizeof(operand));
    if (!op->args) return -1;
    bool literal = false;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!literal && s[0] == '-' && s[1]) {
            if (s[1] == '-') {
                if (!strcmp(s, "--")) literal = true;
                else if (!strcmp(s, "--json")) op->json = true;
                else if (!strcmp(s, "--dry-run")) op->dry = true;
                else if (!strcmp(s, "--force")) s = "-f";
                else if (op->command == RM && !strcmp(s, "--cached")) op->cached = true;
                else if (op->command == RM && !strcmp(s, "--ignore-unmatch")) op->ignore_unmatch = true;
                else if (op->command == MV && !strcmp(s, "--verbose")) op->verbose = true;
                else if (op->command != MV && !strcmp(s, "--quiet")) op->quiet = true;
                else return -1;
                if (s[1] == '-') continue;
            }
            for (s++; *s; s++) {
                if (*s == 'f' && !(op->command == CLEAN && op->force)) op->force = true;
                else if (*s == 'n') op->dry = true;
                else if (*s == 'q' && op->command != MV) op->quiet = true;
                else if (*s == 'r' && op->command == RM) op->recursive = true;
                else if (*s == 'k' && op->command == MV) op->skip = true;
                else if (*s == 'v' && op->command == MV) op->verbose = true;
                else if (*s == 'd' && op->command == CLEAN) op->recursive = true;
                else if (*s == 'x' && op->command == CLEAN) op->all = true;
                else if (*s == 'X' && op->command == CLEAN) op->ignored = true;
                else return -1;
            }
            continue;
        }
        if (!*s || (op->command != MV && (*s == ':' || strpbrk(s, "*?[\\")))) return -1;
        while (s[0] == '.' && s[1] == '/') s += 2;
        size_t len = source_path_trim_len(s);
        bool dir = s[len] == '/';
        if (len == 1 && *s == '.') len = 0;
        if (len && !source_path_is_safe(s, len)) return source_error(op->json, "unsafe worktree path", 128);
        char *p = source_arena_strndup(&op->arena, s, len);
        if (!p) return -1;
        op->args[op->nargs++] = (operand){.path = p, .directory = dir};
    }
    if (op->command == CLEAN ? op->all && op->ignored : op->nargs < (op->command == RM ? 1u : 2u)) return -1;
    return 0;
}

static bool append(operation *op, change c) {
    if (!source_vec_grow((void **)&op->changes, &op->cap, op->count + 1, sizeof(c), 32)) return false;
    op->changes[op->count++] = c;
    return true;
}

static bool under(const char *path, const char *parent) {
    size_t n = strlen(parent);
    return !n || (!strncmp(path, parent, n) && (!path[n] || path[n] == '/'));
}

static void release(int fd) {
    if (fd >= 0) close(fd);
}

static int parent_fd(const char *path, const char **leaf) {
    int fd = AT_FDCWD;
    const char *slash;
    while ((slash = strchr(path, '/'))) {
        char part[SOURCE_PATH_MAX];
        size_t n = (size_t)(slash - path);
        memcpy(part, path, n);
        part[n] = 0;
        int child = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        int err = errno;
        release(fd);
        if (child < 0) {
            errno = err;
            return -1;
        }
        fd = child;
        path = slash + 1;
    }
    *leaf = path;
    return fd;
}

static int compare_entry(const void *x, const void *y) {
    return strcmp(((const source_index_entry *)x)->path, ((const source_index_entry *)y)->path);
}

static int compare_key(const void *x, const void *y) {
    return strcmp(*(const char *const *)x, *(const char *const *)y);
}

static bool prepare_index(operation *op) {
    source_index *idx = &op->index;
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = idx->entries + i;
        if (e->ext_flags || (e->mode != 0100644 && e->mode != 0100755 && e->mode != 0120000) ||
            !source_path_is_safe(e->path, e->path_len) || (i && strcmp(e[-1].path, e->path) >= 0)) return false;
    }
    if (op->command == CLEAN && idx->count) {
        op->keys = source_arena_alloc(&op->arena, idx->count * sizeof(*op->keys), _Alignof(char *));
        if (!op->keys) return false;
        for (size_t i = 0; i < idx->count; i++) {
            source_index_entry *e = idx->entries + i;
            if (!op->cfg.ignore_case) op->keys[i] = e->path;
            else {
                char *key = source_arena_strndup(&op->arena, e->path, e->path_len);
                if (!key) return false;
                source_ascii_tolower_buf(key, e->path_len);
                op->keys[i] = key;
            }
        }
        if (op->cfg.ignore_case) {
#ifdef __APPLE__
            if (mergesort(op->keys, idx->count, sizeof(*op->keys), compare_key)) return false;
#else
            qsort(op->keys, idx->count, sizeof(*op->keys), compare_key);
#endif
        }
    }
    return true;
}

static void *verify_index(void *arg) {
    operation *op = arg;
    return source_index_verified(&op->index, op->cfg.hash_alg) ? NULL : arg;
}

static bool read_index(operation *op, const char *file) {
    source_index *idx = &op->index;
    int rc = source_index_read(file, op->cfg.hash_alg, idx);
    if (rc) {
        idx->version = 2;
        return rc == SOURCE_ERR_NOTFOUND;
    }
    pthread_t thread;
    if (op->command != CLEAN || op->nargs || idx->count <= SOURCE_SCAN_CHUNK ||
        pthread_create(&thread, NULL, verify_index, op)) return !verify_index(op) && prepare_index(op);
    bool ok = prepare_index(op);
    void *error;
    pthread_join(thread, &error);
    return ok && !error;
}

static bool matches_disk(operation *op, const source_index_entry *e, int fd, const char *name, const struct stat *st) {
    if (source_index_entry_is_certifiable(e, &op->index.index_mtime) &&
        source_index_entry_matches_stat(e, st, op->cfg.trust_ctime, op->cfg.file_mode)) return true;
    source_oid oid;
    if (e->mode == 0120000) {
        char target[SOURCE_PATH_MAX];
        ssize_t n = readlinkat(fd, name, target, sizeof(target));
        if (n < 0 || (size_t)n == sizeof(target) ||
            source_hash_git_object(op->cfg.hash_alg, "blob", target, (size_t)n, false, &oid)) return false;
    } else if (!S_ISREG(st->st_mode) || (op->cfg.file_mode && ((st->st_mode ^ e->mode) & 0100u)) ||
               source_hash_blob_at(fd, name, op->cfg.hash_alg, (uint64_t)st->st_size, false, &oid)) return false;
    return source_oid_eq(&oid, &e->oid);
}

static int refuse_plan(operation *op, const char *reason, int code) {
    return source_git_wrapper_active() ? -1 : source_error(op->json, reason, code);
}

static int prepare_rm(operation *op, source_odb *odb, source_oid tree) {
    source_index *idx = &op->index;
    bool pristine = idx->has_root_tree && source_oid_eq(&tree, &idx->root_tree_oid);
    size_t keep = 0;
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = idx->entries + i;
        bool remove = false;
        for (size_t j = 0; j < op->nargs; j++) {
            operand *a = op->args + j;
            if (!under(e->path, a->path)) continue;
            if (strcmp(e->path, a->path)) {
                if (!op->recursive) return refuse_plan(op, "not removing a directory without -r", 128);
            } else if (a->directory) continue;
            a->matched = remove = true;
        }
        if (!remove) {
            idx->entries[keep++] = *e;
            continue;
        }
        const char *name;
        int fd = parent_fd(e->path, &name);
        struct stat st;
        bool exists = fd != -1 && !fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW);
        if (!exists && errno != ENOENT) {
            release(fd);
            return source_error(op->json, "cannot inspect worktree path", 128);
        }
        bool file = exists && !S_ISDIR(st.st_mode);
        if (file && !op->force) {
            source_tree_key key = {0};
            if (!pristine && tree.len && !source_tree_lookup(odb, tree, e->path, &key)) {
                release(fd);
                return -1;
            }
            bool head = pristine || (key.mode == e->mode && !memcmp(key.bytes, e->oid.bytes, e->oid.len));
            if ((op->cached && !head && !matches_disk(op, e, fd, name, &st)) ||
                (!op->cached && (!head || !matches_disk(op, e, fd, name, &st)))) {
                release(fd);
                return refuse_plan(op, "file has staged or local changes; use -f to remove it", 1);
            }
        }
        release(fd);
        if (!append(op, (change){.path = e->path, .display_only = op->cached || !file})) return -1;
    }
    for (size_t i = 0; i < op->nargs; i++)
        if (!op->args[i].matched && !op->ignore_unmatch) return refuse_plan(op, "pathspec did not match any files", 128);
    idx->count = keep;
    return 0;
}

static int plan_rm(operation *op) {
    source_oid head, tree = {0};
    if (op->force) return prepare_rm(op, NULL, tree);
    int rc = source_refs_read_head(op->repo.git_dir, op->repo.common_dir, op->cfg.hash_alg, &head, NULL, 0);
    if (rc == SOURCE_ERR_NOTFOUND) return prepare_rm(op, NULL, tree);
    source_odb odb;
    if (rc || source_odb_open(&odb, op->repo.common_dir, op->cfg.hash_alg)) return -1;
    rc = source_refs_commit_tree(&odb, &head, &tree, NULL, NULL) ? -1 : prepare_rm(op, &odb, tree);
    source_odb_close(&odb);
    return rc;
}

static source_index_entry *tracked(source_index *idx, const char *path) {
    size_t i = source_index_lower_bound(idx, path, strlen(path));
    return i < idx->count && !strcmp(idx->entries[i].path, path) ? idx->entries + i : NULL;
}

static size_t first_child(source_index *idx, const char *path) {
    char prefix[SOURCE_PATH_MAX + 1];
    size_t len = strlen(path);
    memcpy(prefix, path, len);
    prefix[len] = '/';
    size_t i = source_index_lower_bound(idx, prefix, len + 1);
    return i < idx->count && !strncmp(idx->entries[i].path, prefix, len + 1) ? i : idx->count;
}

static int inspect(const char *path, struct stat *st) {
    const char *name;
    int fd = parent_fd(path, &name);
    if (fd == -1) return -1;
    int rc = !fstatat(fd, name, st, AT_SYMLINK_NOFOLLOW) ? 1 : errno == ENOENT ? 0 : -1;
    release(fd);
    return rc;
}

static int plan_move(operation *op, operand src, const char *to) {
    source_index *idx = &op->index;
    const char *from = src.path;
    struct stat st;
    if (!*from || under(to, from) || inspect(from, &st) != 1) return 1;
    bool dir = S_ISDIR(st.st_mode);
    struct stat original = st;
    source_index_entry *entry = tracked(idx, from);
    size_t child = first_child(idx, from);
    if (dir ? (entry || child == idx->count) : (!entry || src.directory || (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)))) return 1;
    int exists = inspect(to, &st);
    source_index_entry *replace = tracked(idx, to);
    if (exists == 1 && op->cfg.ignore_case && source_str_eq_ci(from, to) &&
        st.st_dev == original.st_dev && st.st_ino == original.st_ino) exists = 0;
    if (exists < 0 || (exists && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) ||
        ((exists || replace) && (!op->force || dir)) || first_child(idx, to) != idx->count) return 1;
    for (size_t j = 0; j < op->count; j++) {
        change *c = op->changes + j;
        if (c->display_only) continue;
        if (under(from, c->path) || under(c->path, from) || under(to, c->path) || under(c->to, from) ||
            !strcmp(c->to, to) || (op->cfg.ignore_case && source_str_eq_ci(c->to, to))) return 1;
    }
    char prefix[SOURCE_PATH_MAX];
    source_copy_cstr(prefix, sizeof(prefix), to);
    for (char *p = prefix; (p = strchr(p, '/')); p++) {
        *p = 0;
        if (tracked(idx, prefix)) return 1;
        *p = '/';
    }
    if (!append(op, (change){.path = from, .to = to, .directory = dir, .entry = entry, .replace = replace})) return -1;
    if (dir) {
        size_t n = strlen(from);
        for (size_t i = child; i < idx->count && under(idx->entries[i].path, from); i++) {
            source_index_entry *e = idx->entries + i;
            if (source_path_join(prefix, sizeof(prefix), to, e->path + n + 1)) return -1;
            char *dest = source_arena_strndup(&op->arena, prefix, strlen(prefix));
            if (!dest || !append(op, (change){.path = e->path, .to = dest, .entry = e, .display_only = true})) return -1;
        }
    }
    return 0;
}

static int plan_mv(operation *op) {
    operand dst = op->args[op->nargs - 1];
    struct stat st;
    bool into = !*dst.path || (inspect(dst.path, &st) == 1 && S_ISDIR(st.st_mode));
    if (!into && (op->nargs > 2 || dst.directory)) return refuse_plan(op, "destination is not a directory", 128);
    for (size_t i = 0; i + 1 < op->nargs; i++) {
        operand src = op->args[i];
        const char *to = dst.path;
        if (into) {
            const char *base = strrchr(src.path, '/');
            base = base ? base + 1 : src.path;
            if (*to) {
                char path[SOURCE_PATH_MAX];
                if (source_path_join(path, sizeof(path), to, base)) return -1;
                to = source_arena_strndup(&op->arena, path, strlen(path));
                if (!to) return -1;
            } else to = base;
        }
        int rc = plan_move(op, src, to);
        if (rc < 0) return -1;
        if (rc && !op->skip) return refuse_plan(op, "invalid source or destination already exists", 128);
    }
    for (size_t i = 0; i < op->count; i++) {
        change *c = op->changes + i;
        if (c->replace) c->replace->path = NULL;
        if (c->entry) {
            c->entry->path = c->to;
            c->entry->path_len = (uint32_t)strlen(c->to);
        }
    }
    source_index *idx = &op->index;
    size_t keep = 0;
    for (size_t i = 0; i < idx->count; i++)
        if (idx->entries[i].path) idx->entries[keep++] = idx->entries[i];
    idx->count = keep;
    if (keep) qsort(idx->entries, keep, sizeof(*idx->entries), compare_entry);
    return 0;
}

typedef struct excludes {
    const struct excludes *parent;
    struct excludes *next;
    source_pattern_rule *rules;
    size_t count, offset;
    bool removing;
} excludes;

static bool load_rules(operation *op, excludes *set, int parent, const char *path) {
    if (op->all) return true;
    uint8_t *raw;
    size_t len;
    int rc;
    if (parent == AT_FDCWD) {
        rc = source_read_entire_file(path, &raw, &len);
        if (rc) return rc == SOURCE_ERR_NOTFOUND;
    } else {
        int fd = openat(parent, path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT || errno == ELOOP;
        struct stat st;
        bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0;
        len = ok ? (size_t)st.st_size : 0;
        raw = ok ? malloc(len + 1) : NULL;
        ok = raw && read(fd, raw, len + 1) == st.st_size;
        close(fd);
        if (!ok) {
            free(raw);
            return false;
        }
    }
    size_t bom = len >= 3 && !memcmp(raw, "\xef\xbb\xbf", 3) ? 3u : 0u;
    rc = source_parse_pattern_rules(raw + bom, len - bom, op->cfg.ignore_case ? SOURCE_RULE_IGNORE_CASE : 0,
                                    &set->rules, &set->count, NULL);
    free(raw);
    for (size_t i = 0; i < set->count; i++) {
        source_pattern_rule *r = set->rules + i;
        if (source_has_complex_wildmatch(r->pat, r->pat_len, op->cfg.ignore_case)) return false;
    }
    return !rc;
}

static bool excluded(const excludes *set, const char *path, bool dir) {
    for (; set; set = set->parent) {
        int match = source_pattern_last_match(path + set->offset, dir, set->rules, set->count);
        if (match) return match > 0;
    }
    return false;
}

typedef struct {
    const excludes *parent;
    const char *path;
    int fd;
    bool ignored;
} scan_job;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    scan_job jobs[32];
    size_t count, active;
    bool failed;
} scan_queue;

typedef struct {
    operation *op;
    scan_queue *queue;
    excludes *loaded;
    source_buf entries;
    char path[SOURCE_PATH_MAX], folded[SOURCE_PATH_MAX];
} walk;

static bool enqueue(walk *w, int fd, size_t len, const excludes *parent, bool ignored) {
    scan_queue *q = w->queue;
    const char *path = source_arena_strndup(&w->op->arena, w->path, len);
    if (!path || pthread_mutex_trylock(&q->lock)) return false;
    bool queued = q->count < sizeof(q->jobs) / sizeof(*q->jobs);
    if (queued) {
        q->jobs[q->count++] = (scan_job){parent, path, fd, ignored};
        pthread_cond_signal(&q->ready);
    }
    pthread_mutex_unlock(&q->lock);
    return queued;
}

enum { KEPT, EMPTY, NESTED_REPO, PARTIAL };

static int partial_group(operation *op, const char *path, size_t len, size_t first) {
    const char *group = source_arena_strndup(&op->arena, path, len);
    if (!group) return -1;
    size_t removed = 0;
    for (size_t i = first; i < op->count; i++) {
        change *c = op->changes + i;
        if (c->group) c->order -= removed;
        else if (c->display_only) c->order = i - removed;
        else removed++;
    }
    for (size_t i = first; i < op->count; i++) {
        change *c = op->changes + i;
        if (!c->group && !c->display_only) c->order = op->count - removed--;
        c->group = group;
    }
    return PARTIAL;
}

static int scan_dir(walk *w, int fd, size_t len, const excludes *parent, bool inherited, bool removing);

static bool contains(operation *op, const char *path, size_t len) {
    size_t lo = 0, hi = op->index.count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int cmp = strncmp(op->keys[mid], path, len);
        if (!cmp) return true;
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

static int scan_item(walk *w, int fd, const char *name, unsigned char type, const excludes *rules, bool inherited) {
    operation *op = w->op;
    char *path = w->path;
    size_t len = rules->offset + strlen(name);
    if (len + 2 >= sizeof(w->path)) return -1;
    memcpy(path + rules->offset, name, len - rules->offset + 1);
    bool dir = type == DT_DIR;
    if (type == DT_UNKNOWN) {
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) return -1;
        dir = S_ISDIR(st.st_mode);
    }
    bool selected = !op->nargs, ancestor = false;
    for (size_t i = 0; i < op->nargs; i++) {
        operand a = op->args[i];
        if (under(path, a.path) && (dir || !a.directory || strcmp(path, a.path))) selected = true;
        if (dir && under(a.path, path)) ancestor = true;
    }
    if (!selected && !ancestor) return 0;
    char *key = path;
    if (op->cfg.ignore_case) {
        memcpy(w->folded, path, len + 1);
        source_ascii_tolower_buf(w->folded, len);
        key = w->folded;
    }
    if (contains(op, key, len + 1)) return 0;
#ifdef __APPLE__
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p >= 128) return -1;
#endif
    bool ignored = inherited || excluded(rules, key, dir);
    if (ignored && !op->ignored) return 0;
    size_t first = op->count;
    if (dir) {
        key[len] = '/';
        bool indexed = contains(op, key, len + 1);
        key[len] = 0;
        bool descend = op->recursive || op->nargs;
        if (!indexed && !descend && (!op->ignored || ignored)) return 0;
        int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (sub < 0) return -1;
        const excludes *parent = rules->count ? rules : rules->parent;
        if (indexed && w->queue && enqueue(w, sub, len, parent, ignored)) return 0;
        int empty = scan_dir(w, sub, len, parent, ignored, !indexed && selected && ignored == op->ignored);
        path[len] = 0;
        if (empty == NESTED_REPO) {
            if (rules->removing && !op->json && !op->quiet) {
                char *copy = source_arena_strndup(&op->arena, path, len);
                if (!copy || !append(op, (change){.path = copy, .display_only = true})) return -1;
            }
            return rules->removing ? PARTIAL : KEPT;
        }
        if (empty == PARTIAL) {
            if (indexed || !descend || !selected || (op->quiet && !op->json)) return KEPT;
            return partial_group(op, path, len, first);
        }
        if (empty <= 0) return empty;
        if (!descend) op->count = first;
        if (indexed || !descend || !selected || (op->ignored && !ignored && op->count == first)) return 0;
        for (size_t i = first; i < op->count; i++) op->changes[i].hidden = true;
    } else if (ignored != op->ignored) return 0;
    char *copy = source_arena_strndup(&op->arena, path, len);
    return copy && append(op, (change){.path = copy, .directory = dir}) ? 1 : -1;
}

static int scan_dir(walk *w, int fd, size_t len, const excludes *parent, bool inherited, bool removing) {
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return -1;
    }
    source_buf *entries = &w->entries;
    size_t start = entries->len;
    bool ignore = false;
    int empty = EMPTY;
    size_t first = w->op->count;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) empty = -1;
            break;
        }
        const char *name = de->d_name;
        if (*name == '.') {
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            if (source_str_eq_ci(name, ".git")) {
                struct stat st;
                if (!len || (fstatat(fd, ".git", &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT)) {
                    empty = 0;
                    continue;
                }
                empty = NESTED_REPO;
                goto done;
            }
            if (source_str_eq_ci(name, ".gitignore")) ignore = true;
        }
        if (source_buf_append_ch(entries, (char)de->d_type) || source_buf_append(entries, name, strlen(name) + 1)) {
            empty = -1;
            break;
        }
    }
    if (len) w->path[len++] = '/';
    excludes local = {.parent = parent, .offset = len, .removing = removing};
    excludes *rules = &local;
    if (ignore && !inherited && !load_rules(w->op, &local, fd, ".gitignore")) empty = -1;
    else if (w->queue && local.count) {
        excludes *saved = source_arena_alloc(&w->op->arena, sizeof(*saved), _Alignof(excludes));
        if (!saved) empty = -1;
        else {
            *saved = local;
            saved->next = w->loaded;
            w->loaded = rules = saved;
        }
    }
    for (size_t pos = start; empty >= 0 && pos < entries->len;) {
        unsigned char type = (unsigned char)entries->data[pos++];
        const char *name = entries->data + pos;
        pos += strlen(name) + 1;
        int rc = scan_item(w, fd, name, type, rules, inherited);
        if (rc <= 0 || (rc == PARTIAL && empty == EMPTY)) empty = rc;
    }
    if (empty == KEPT && removing) {
        for (size_t i = first; i < w->op->count; i++) {
            change *c = w->op->changes + i;
            if (c->display_only && !c->group) c->hidden = true;
        }
    }
    if (rules == &local) source_free_pattern_rules(local.rules, local.count);
done:
    entries->len = start;
    closedir(d);
    return empty;
}

static void *scan_worker(void *arg) {
    walk *w = arg;
    scan_queue *q = w->queue;
    pthread_mutex_lock(&q->lock);
    while (!q->failed) {
        if (!q->count) {
            if (!q->active) break;
            pthread_cond_wait(&q->ready, &q->lock);
            continue;
        }
        scan_job job = q->jobs[--q->count];
        q->active++;
        pthread_mutex_unlock(&q->lock);
        size_t len = strlen(job.path);
        memcpy(w->path, job.path, len);
        int rc = scan_dir(w, job.fd, len, job.parent, job.ignored, false);
        pthread_mutex_lock(&q->lock);
        if (rc < 0) q->failed = true;
        q->active--;
    }
    pthread_cond_broadcast(&q->ready);
    pthread_mutex_unlock(&q->lock);
    source_buf_free(&w->entries);
    return NULL;
}

static int scan_tree(operation *op, int fd, const excludes *info) {
    size_t limit = op->nargs || op->index.count <= SOURCE_SCAN_CHUNK ? 1 : (size_t)source_cpu_count();
    walk walks[8] = {{.op = op}};
    if (limit == 1) {
        int rc = scan_dir(walks, fd, 0, info, false, false);
        source_buf_free(&walks->entries);
        return rc < 0 ? -1 : 0;
    }
    scan_queue q = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER,
                    .jobs = {{.fd = fd, .path = "", .parent = info}}, .count = 1};
    walks[0].queue = &q;
    pthread_t threads[7];
    size_t n = 0;
    while (n < 7 && n + 1 < limit && (n + 1) * SOURCE_SCAN_CHUNK < op->index.count) {
        operation *part = malloc(sizeof(*part));
        if (!part) break;
        *part = *op;
        part->arena.head = NULL;
        walks[n + 1].op = part;
        walks[n + 1].queue = &q;
        if (pthread_create(&threads[n], NULL, scan_worker, walks + n + 1)) {
            free(part);
            break;
        }
        n++;
    }
    scan_worker(walks);
    for (size_t i = 0; i < n; i++) pthread_join(threads[i], NULL);
    while (q.count) close(q.jobs[--q.count].fd);
    pthread_cond_destroy(&q.ready);
    pthread_mutex_destroy(&q.lock);
    for (size_t i = 0; i <= n; i++) {
        for (excludes *s = walks[i].loaded; s; s = s->next) source_free_pattern_rules(s->rules, s->count);
        if (!i) continue;
        operation *part = walks[i].op;
        for (size_t j = 0; j < part->count && !q.failed; j++)
            if (!append(op, part->changes[j])) q.failed = true;
        while (part->arena.head) {
            source_arena_block *block = part->arena.head;
            part->arena.head = block->next;
            block->next = op->arena.head;
            op->arena.head = block;
        }
        free(part->changes);
        free(part);
    }
    return q.failed ? -1 : 0;
}

static int plan_clean(operation *op) {
    excludes global = {0}, info = {.parent = &global};
    char *file = op->cfg.excludes_file;
    char path[SOURCE_PATH_MAX];
    int rc = -1;
    if ((!(*file || source_xdg_git_path("ignore", file, SOURCE_PATH_MAX)) || load_rules(op, &global, AT_FDCWD, file)) &&
        !source_path_join(path, sizeof(path), op->repo.common_dir, "info/exclude") && load_rules(op, &info, AT_FDCWD, path)) {
        int fd = open(".", O_RDONLY | O_DIRECTORY);
        if (fd >= 0) rc = scan_tree(op, fd, &info);
    }
    source_free_pattern_rules(info.rules, info.count);
    source_free_pattern_rules(global.rules, global.count);
    return rc;
}

static void prune_parents(const char *file) {
    char path[SOURCE_PATH_MAX];
    source_copy_cstr(path, sizeof(path), file);
    char *slash;
    while ((slash = strrchr(path, '/'))) {
        *slash = 0;
        const char *name;
        int fd = parent_fd(path, &name);
        if (fd == -1) return;
        int rc = unlinkat(fd, name, AT_REMOVEDIR);
        release(fd);
        if (rc) return;
    }
}

static int move_file(int fd, const char *name, const char *path, bool force) {
    const char *leaf;
    int dest = parent_fd(path, &leaf);
    if (dest == -1) return -1;
    int rc;
    if (force) rc = renameat(fd, name, dest, leaf);
#ifdef __linux__
    else rc = renameat2(fd, name, dest, leaf, RENAME_NOREPLACE);
#else
    else rc = renameatx_np(fd, name, dest, leaf, RENAME_EXCL);
#endif
    release(dest);
    return rc;
}

static int apply(operation *op) {
    for (size_t i = 0; i < op->count; i++) {
        change *c = op->changes + i;
        if (c->display_only) continue;
        const char *name;
        int fd = parent_fd(c->path, &name);
        int rc = -1;
        if (fd != -1) {
            size_t prefix = (size_t)(name - c->path);
            for (;;) {
                rc = c->to ? move_file(fd, name, c->to, op->force) : unlinkat(fd, name, c->directory ? AT_REMOVEDIR : 0);
                if (op->command != CLEAN || rc || i + 1 == op->count || c[1].display_only ||
                    strncmp(c->path, c[1].path, prefix) || strchr(c[1].path + prefix, '/')) break;
                i++;
                c++;
                name = c->path + prefix;
            }
        }
        int err = errno;
        release(fd);
        if (rc && (c->to || err != ENOENT)) return source_error(op->json, strerror(err), 1);
        if (op->command == RM) prune_parents(c->path);
    }
    return 0;
}

static int compare_change(const void *x, const void *y) {
    const change *a = x, *b = y;
    if (a->group && a->group == b->group) return (a->order > b->order) - (a->order < b->order);
    const unsigned char *p = (const unsigned char *)(a->group ? a->group : a->path);
    const unsigned char *q = (const unsigned char *)(b->group ? b->group : b->path);
    while (*p && *p == *q) p++, q++;
    if (!*p && (a->directory || a->group) && *q && *q < '/') return 1;
    if (!*q && (b->directory || b->group) && *p && *p < '/') return -1;
    return *p - *q;
}

static void report(operation *op) {
    if (!op->json && (op->quiet || (op->command == MV && !op->verbose && !op->dry))) return;
    if (op->command == CLEAN && op->count) qsort(op->changes, op->count, sizeof(change), compare_change);
    if (!op->json && op->dry && op->command == MV)
        for (size_t i = 0; i < op->count; i++)
            printf("Checking rename of '%s' to '%s'\n", op->changes[i].path, op->changes[i].to);
    source_buf out = {0};
    if (op->json) source_buf_append_str(&out, op->command == MV ? "{\"moved\":[" : "{\"removed\":[");
    bool comma = false;
    for (size_t i = 0; i < op->count; i++) {
        change *c = op->changes + i;
        if (c->hidden) continue;
        if (op->json) {
            if (c->to && c->display_only) continue;
            if (comma) source_buf_append_ch(&out, ',');
            if (c->to) {
                source_json_append_kv(&out, "{\"from\":", c->path);
                source_json_append_kv(&out, ",\"to\":", c->to);
                source_buf_append_ch(&out, '}');
            } else source_json_append_escaped(&out, c->path);
            comma = true;
        } else if (c->to) printf("Renaming %s to %s\n", c->path, c->to);
        else if (op->command == RM) printf("rm '%s'\n", c->path);
        else if (c->display_only) printf("%s repository %s\n", op->dry ? "Would skip" : "Skipping", c->path);
        else printf("%s %s%s\n", op->dry ? "Would remove" : "Removing", c->path, c->directory && !c->group ? "/" : "");
    }
    if (op->json) {
        source_buf_appendf(&out, "],\"dry_run\":%s}\n", op->dry ? "true" : "false");
        source_flush_buf_stdout(&out);
    }
}

static int execute(operation *op) {
    source_repo *r = &op->repo;
    source_config *cfg = &op->cfg;
    source_config_extra extra;
    char file[SOURCE_PATH_MAX], cwd[SOURCE_PATH_MAX];
    if (source_repo_env() || source_env_any("GIT_INDEX_FILE\0GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0"
                                          "GIT_ICASE_PATHSPECS\0GIT_GLOB_PATHSPECS\0GIT_CONFIG_PARAMETERS\0") ||
        source_repo_discover(NULL, r) || r->is_bare || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, r->top_level) ||
        source_config_load(r->git_dir, r->common_dir, r->top_level, NULL, cfg, &extra) ||
        extra.has_invalid_config || extra.has_worktree || extra.has_onbranch_include || cfg->sparse_checkout ||
        cfg->has_reftable || cfg->has_fsmonitor || cfg->has_promisor || cfg->is_bare ||
        source_path_join(file, sizeof(file), r->git_dir, "index")) return -1;
    if (op->command == CLEAN && extra.clean_require_force && !op->force && !op->dry)
        return source_error(op->json, "clean.requireForce is true; use -f or -n", 128);
    char lock[SOURCE_PATH_MAX];
    bool write = !op->dry && op->command != CLEAN;
    int fd = -1;
    if (write && (source_path_join(lock, sizeof(lock), r->git_dir, "index.lock") ||
                  (fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666)) < 0))
        return source_error(op->json, "cannot lock index", 128);
    int rc = -1;
    if (read_index(op, file)) rc = op->command == CLEAN ? plan_clean(op) : op->command == MV ? plan_mv(op) : plan_rm(op);
    source_index *idx = &op->index;
    bool publish = write && op->count;
    if (!rc && publish) {
        for (size_t i = 0; i < idx->count; i++)
            if (idx->entries[i].mtime_sec >= idx->index_mtime.tv_sec) idx->entries[i].file_size = 0;
        if (source_index_write_locked(fd, cfg->hash_alg, idx, false))
            rc = source_error(op->json, "cannot write index", 128);
    }
    if (write && close(fd) && !rc) rc = source_error(op->json, "cannot write index", 128);
    if (!rc && !op->dry) rc = apply(op);
    if (write && source_finish_lock(lock, file, !rc && publish)) rc = source_error(op->json, "cannot publish index", 128);
    if (!rc) report(op);
    return rc;
}

SOURCE_COLD int source_edit_worktree_ops(int argc, char **argv) {
    operation op = {.arena.default_block_size = 16384};
    int rc = parse(&op, argc, argv);
    if (!rc) rc = execute(&op);
    source_index_free(&op.index);
    source_arena_free(&op.arena);
    free(op.args);
    free(op.changes);
    return rc;
}
