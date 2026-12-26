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

static bool read_index(operation *op, const char *file) {
    source_index *idx = &op->index;
    int rc = source_index_read(file, op->cfg.hash_alg, idx);
    if (rc) {
        idx->version = 2;
        return rc == SOURCE_ERR_NOTFOUND;
    }
    if (!source_index_verified(idx, op->cfg.hash_alg)) return false;
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = idx->entries + i;
        if (e->ext_flags || (e->mode != 0100644 && e->mode != 0100755 && e->mode != 0120000) ||
            !source_path_is_safe(e->path, e->path_len) || (i && strcmp(e[-1].path, e->path) >= 0)) return false;
    }
    return true;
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
    source_pattern_rule *rules;
    size_t count, offset;
    bool removing;
} excludes;

static bool load_rules(operation *op, excludes *set, const char *path, bool local) {
    if (op->all) return true;
    struct stat st;
    if (local) {
        if (lstat(path, &st)) return errno == ENOENT;
        if (!S_ISREG(st.st_mode)) return S_ISLNK(st.st_mode);
    }
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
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
    char path[SOURCE_PATH_MAX], folded[SOURCE_PATH_MAX];
} walk;

static int scan_dir(operation *op, walk *w, int fd, size_t len, const excludes *parent, bool inherited, bool removing);

static int scan_item(operation *op, walk *w, int fd, const struct dirent *de, const excludes *rules, bool inherited) {
    const char *name = de->d_name;
    char *path = w->path;
    size_t len = rules->offset + strlen(name);
    if (len + 2 >= sizeof(w->path)) return -1;
    memcpy(path + rules->offset, name, len - rules->offset + 1);
    bool dir = de->d_type == DT_DIR;
    if (de->d_type == DT_UNKNOWN) {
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
    const char *key = path;
    if (op->cfg.ignore_case) {
        memcpy(w->folded, path, len + 1);
        source_ascii_tolower_buf(w->folded, len);
        key = w->folded;
    }
    if (tracked(&op->index, key)) return 0;
#ifdef __APPLE__
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p >= 128) return -1;
#endif
    bool ignored = inherited || excluded(rules, key, dir);
    if (ignored && !op->ignored) return 0;
    size_t first = op->count;
    if (dir) {
        bool indexed = first_child(&op->index, key) < op->index.count;
        bool descend = op->recursive || op->nargs;
        if (!indexed && !descend && (!op->ignored || ignored)) return 0;
        int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (sub < 0) return -1;
        struct stat st;
        if (!fstatat(sub, ".git", &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) {
            close(sub);
            if (rules->removing && !op->json && !op->quiet) {
                char *copy = source_arena_strndup(&op->arena, path, len);
                if (!copy || !append(op, (change){.path = copy, .display_only = true})) return -1;
            }
            return 0;
        }
        int empty = scan_dir(op, w, sub, len, rules, ignored, !indexed && selected && ignored == op->ignored);
        path[len] = 0;
        if (empty <= 0) return empty;
        if (!descend) op->count = first;
        if (indexed || !descend || !selected || (op->ignored && !ignored && op->count == first)) return 0;
        for (size_t i = first; i < op->count; i++) op->changes[i].hidden = true;
    } else if (ignored != op->ignored) return 0;
    char *copy = source_arena_strndup(&op->arena, path, len);
    return copy && append(op, (change){.path = copy, .directory = dir}) ? 1 : -1;
}

static int scan_dir(operation *op, walk *w, int fd, size_t len, const excludes *parent, bool inherited, bool removing) {
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return -1;
    }
    if (len) w->path[len++] = '/';
    excludes local = {.parent = parent, .offset = len, .removing = removing};
    int empty = 1;
    if (len + sizeof(".gitignore") > sizeof(w->path)) empty = -1;
    else if (!inherited && !op->all) {
        memcpy(w->path + len, ".gitignore", sizeof(".gitignore"));
        if (!load_rules(op, &local, w->path, true)) empty = -1;
    }
    while (empty >= 0) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) empty = -1;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        int rc = source_str_eq_ci(de->d_name, ".git") ? 0 : scan_item(op, w, fd, de, &local, inherited);
        if (rc <= 0) empty = rc;
    }
    source_free_pattern_rules(local.rules, local.count);
    closedir(d);
    return empty;
}

static int plan_clean(operation *op) {
    source_index *idx = &op->index;
    if (op->cfg.ignore_case && idx->count) {
        for (size_t i = 0; i < idx->count; i++) {
            source_index_entry *e = idx->entries + i;
            char *key = source_arena_strndup(&op->arena, e->path, e->path_len);
            if (!key) return -1;
            source_ascii_tolower_buf(key, e->path_len);
            e->path = key;
        }
        qsort(idx->entries, idx->count, sizeof(*idx->entries), compare_entry);
    }
    excludes global = {0}, info = {.parent = &global};
    char *file = op->cfg.excludes_file;
    walk w;
    int rc = -1;
    if ((!(*file || source_xdg_git_path("ignore", file, SOURCE_PATH_MAX)) || load_rules(op, &global, file, false)) &&
        !source_path_join(w.path, sizeof(w.path), op->repo.common_dir, "info/exclude") && load_rules(op, &info, w.path, false)) {
        int fd = open(".", O_RDONLY | O_DIRECTORY);
        if (fd >= 0 && scan_dir(op, &w, fd, 0, &info, false, false) >= 0) rc = 0;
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
        int rc = fd == -1 ? -1 : c->to ? move_file(fd, name, c->to, op->force) :
                 unlinkat(fd, name, c->directory ? AT_REMOVEDIR : 0);
        int err = errno;
        release(fd);
        if (rc && (c->to || err != ENOENT)) return source_error(op->json, strerror(err), 1);
        if (op->command == RM) prune_parents(c->path);
    }
    return 0;
}

static int compare_change(const void *x, const void *y) {
    return strcmp(((const change *)x)->path, ((const change *)y)->path);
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
        else printf("%s %s%s\n", op->dry ? "Would remove" : "Removing", c->path, c->directory ? "/" : "");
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
