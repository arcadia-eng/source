#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "config.h"
#include "hash.h"
#include "history.h"
#include "index.h"
#include "refs.h"
#include "tree.h"
#include "util.h"
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#include <sys/attr.h>
#include <sys/event.h>
#else
#include <sys/inotify.h>
#endif
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static source_repo repo;
static source_config cfg;
static source_index idx;
static source_index_entry absent;
static source_oid head_oid, upstream_oid;
static const char *tracking;
static unsigned ahead, behind;
static char branch[SOURCE_PATH_MAX];
static bool copies, detect_renames, raw_paths;
static char root[SOURCE_PATH_MAX];

enum { UNTRACKED_NO = 1, UNTRACKED_ALL, UNTRACKED_NORMAL, V2, BRANCH = 8, NUL = 16, NO_RENAMES = 32 };

typedef struct Path Path;
struct Path {
    Path *next, *modified, **link, *recheck;
    const source_index_entry *entry;
    source_index_entry *before;
    size_t slot;
    unsigned work_mode;
    unsigned refreshed;
    unsigned children;
    char x, y;
    bool linked, inspected;
    char name[];
};

static Path **table, **dirty, *modified;
static Path *links;
static char untracked;
static bool ordered, default_order, native_diff, raw_blobs;
static size_t buckets, count, capacity, transient;
static unsigned pass;
static source_arena arena;

static Path **path_bucket(const char *name, size_t len) {
    size_t h = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned c = (unsigned char)name[i];
        if (cfg.ignore_case && c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        h = h * 131 + c;
    }
    return &table[h % buckets];
}

static Path *lookup_n(const char *name, size_t len, bool create) {
    Path **head = path_bucket(name, len);
    for (Path *p = *head; p; p = p->next)
        if ((!strncmp(p->name, name, len) && !p->name[len]) ||
            (cfg.ignore_case && (p->entry || p->children) && source_str_eq_ci_n(name, len, p->name)))
            return p;
    if (!create)
        return NULL;
    Path *p = source_arena_alloc(&arena, sizeof(*p) + len + 1, _Alignof(Path));
    if (!p)
        return NULL;
    *p = (Path){.next = *head, .x = ' ', .y = ' '};
    memcpy(p->name, name, len);
    p->name[len] = 0;
    *head = p;
    return p;
}

static Path *lookup(const char *name) { return lookup_n(name, strlen(name), true); }

static int append_name(source_buf *out, const char *name) {
    return source_buf_append(out, name, strlen(name) + 1);
}

static bool mark(Path *p, char x, char y) {
    if (!p)
        return false;
    if (p->x == x && p->y == y)
        return true;
    if (p->link) {
        *p->link = p->modified;
        if (p->modified)
            p->modified->link = p->link;
        p->link = NULL;
    }
    if (x != '?' && y != ' ') {
        p->modified = modified;
        if (modified)
            modified->link = &p->modified;
        modified = p;
        p->link = &modified;
    }
    ordered = false;
    if (x == ' ' && y == ' ') {
        if (p->slot) {
            dirty[p->slot - 1] = dirty[--count];
            dirty[p->slot - 1]->slot = p->slot;
            p->slot = 0;
        }
    } else if (!p->slot) {
        if (!source_vec_grow((void **)&dirty, &capacity, count + 1, sizeof(*dirty), 32))
            return false;
        dirty[count++] = p;
        p->slot = count;
    }
    p->x = x;
    p->y = y;
    return true;
}

static SOURCE_COLD void clear_snapshot(void) {
    source_index_free(&idx);
    source_arena_free(&arena);
    modified = links = NULL;
    free(table);
    table = NULL;
    free(dirty);
    dirty = NULL;
    count = capacity = 0;
}

typedef struct Stamp Stamp;
struct Stamp {
    Stamp *next;
    struct stat st;
    char path[];
};
static Stamp *stamps;

static SOURCE_COLD const char *remember(const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    if (!source_path_join_rel(dir, name, path, sizeof(path)))
        return NULL;
    for (Stamp *s = stamps; s; s = s->next)
        if (!strcmp(s->path, path))
            return s->path;
    Stamp *s = source_arena_alloc(&arena, sizeof(*s) + strlen(path) + 1, _Alignof(Stamp));
    if (!s)
        return NULL;
    *s = (Stamp){.next = stamps};
    strcpy(s->path, path);
    if (stat(path, &s->st) && errno != ENOENT)
        return NULL;
    stamps = s;
    return s->path;
}

static bool current(void) {
    for (Stamp *s = stamps; s; s = s->next) {
        struct stat st = {0}, *old = &s->st;
        if (stat(s->path, &st) && errno != ENOENT)
            return false;
        if (S_ISDIR(old->st_mode) && st.st_dev == old->st_dev && st.st_ino == old->st_ino)
            continue;
        if (!source_stat_matches(&st, old, false))
            return false;
    }
    return true;
}

static SOURCE_COLD bool raw_attributes(const char *path) {
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT;
    uint8_t *data;
    size_t len;
    if (!S_ISREG(st.st_mode) || source_read_entire_file(path, &data, &len))
        return false;
    const char *text = (const char *)data;
    for (const char *rule = "diff\0binary\0[attr]\0ident\0 text\0\ttext\0 crlf\0\tcrlf\0";
         native_diff && *rule; rule += strlen(rule) + 1)
        if (strstr(text, rule))
            native_diff = false;
    unsigned rules = source_attr_blob_rules(data, len, false);
    raw_blobs &= !rules;
    bool ok = !memchr(data, 0, len) && !(rules & SOURCE_ATTR_RULE_CHECKOUT);
    free(data);
    return ok;
}

static SOURCE_COLD const char *remember_config_path(const char *dir, const char *value) {
    if (!strncmp(value, "~/", 2)) {
        const char *home = source_getenv_nonempty("HOME");
        return home ? remember(home, value + 2) : NULL;
    }
    if (*value == '~' || !strncmp(value, "%(prefix)/", 10))
        return NULL;
    return remember(dir, value);
}

static SOURCE_COLD bool remember_origin(const char *origin, const char *key, const char *value) {
    if (strncmp(origin, "file:", 5))
        return !strcmp(origin, "command line:");
    const char *path = remember(root, origin + 5);
    if (!path)
        return false;
    bool include = !strcmp(key, "include.path") ||
                   (!strncmp(key, "includeif.", 10) && !strcmp(strrchr(key, '.'), ".path"));
    if (!include || !value || !*value)
        return true;
    char dir[SOURCE_PATH_MAX];
    return !source_path_dirname(path, dir, sizeof(dir)) && remember_config_path(dir, value);
}

static SOURCE_COLD const char *track_branch(const source_buf *list, const char *remote, const char *merge) {
    if (!remote || strncmp(merge, "refs/heads/", 11))
        return NULL;
    char ref[SOURCE_PATH_MAX];
    const char *name = merge + 11;
    if (strcmp(remote, ".")) {
        char rule[SOURCE_PATH_MAX];
        if ((size_t)snprintf(rule, sizeof(rule), "remote.%s.fetch\n+refs/heads/"
                             "*:refs/remotes/%s/" "*", remote, remote) >= sizeof(rule) ||
            source_word_index(rule, list->data) < 0 ||
            (size_t)snprintf(ref, sizeof(ref), "refs/remotes/%s/%s", remote, name) >= sizeof(ref))
            return NULL;
        merge = ref;
        name = ref + 13;
    }
    const char *path;
    if (!source_refs_is_valid_branch_name(name) || !(path = remember(repo.common_dir, merge)) ||
        source_read_symref_joined(repo.common_dir, merge, NULL, 0) ||
        source_refs_is_ambiguous_name(repo.git_dir, repo.common_dir, cfg.hash_alg, name))
        return NULL;
    int rc = source_refs_resolve_ref(repo.git_dir, repo.common_dir, cfg.hash_alg, merge, &upstream_oid);
    if (rc == SOURCE_ERR_NOTFOUND)
        upstream_oid.len = 0;
    else if (rc)
        return NULL;
    return path + strlen(path) - strlen(name);
}

static SOURCE_COLD __attribute__((noinline)) bool count_branches(history *h) {
    commit *queue[4096];
    size_t tail = 2;
    bool linear = true, joined = false;
    queue[0] = source_graph_commit(h, &head_oid);
    queue[1] = source_graph_commit(h, &upstream_oid);
    if (!queue[0] || !queue[1])
        return false;
    queue[0]->marks = POSITIVE;
    queue[1]->marks = NEGATIVE;
    for (size_t i = 0; i < tail; i++) {
        commit *c = queue[i];
        if (linear && joined && !c->loaded)
            continue;
        if (!source_graph_load(h, c))
            return false;
        linear &= c->count <= 1;
        for (size_t j = 0; j < c->count; j++) {
            commit *p = c->parents[j];
            if ((p->marks & c->marks) == c->marks)
                continue;
            if (tail == sizeof(queue) / sizeof(*queue))
                return false;
            joined |= p->marks != 0;
            p->marks |= c->marks;
            queue[tail++] = p;
        }
    }
    for (size_t i = 0; i < tail; i++) {
        ahead += queue[i]->marks == POSITIVE;
        behind += queue[i]->marks == NEGATIVE;
    }
    return true;
}

static SOURCE_COLD bool branch_status(source_buf *out, char end) {
    if (!ahead && !behind && upstream_oid.len && !source_oid_eq(&head_oid, &upstream_oid)) {
        for (const char *file = "shallow\0info/grafts\0"; *file; file += strlen(file) + 1) {
            const char *path = remember(repo.common_dir, file);
            if (!path || !access(path, F_OK))
                return false;
        }
        history h = {0};
        if (!head_oid.len || source_odb_prepare(&h.odb, repo.common_dir, cfg.hash_alg))
            return false;
        bool ok = source_graph_open(&h) && count_branches(&h);
        source_graph_close(&h);
        source_odb_close(&h.odb);
        if (!ok)
            return false;
    }
    return !source_buf_appendf(out, "# branch.upstream %s%c", tracking, end) &&
           (!upstream_oid.len || !source_buf_appendf(out, "# branch.ab +%u -%u%c", ahead, behind, end));
}

static SOURCE_COLD bool parse_config(source_buf *list) {
    source_config_init(&cfg);
    untracked = UNTRACKED_NORMAL;
    copies = false;
    const char *remote = NULL, *merge = NULL;
    char merge_key[SOURCE_PATH_MAX + 16], remote_key[SOURCE_PATH_MAX + 16];
    snprintf(remote_key, sizeof(remote_key), "branch.%s.remote", branch);
    snprintf(merge_key, sizeof(merge_key), "branch.%s.merge", branch);
    default_order = true;
    const char *excludes = NULL;
    bool attributes = false;
    for (size_t i = 0; i < list->len;) {
        const char *origin;
        char *value;
        char *key = source_config_next(list, &i, &origin, &value, NULL);
        if (!key || !remember_origin(origin, key, value))
            return false;
        static const char keys[] =
            "core.filemode\0core.ignorecase\0core.sparsecheckout\0core.autocrlf\0core.fsmonitor\0"
            "core.excludesfile\0core.attributesfile\0extensions.refstorage\0extensions.objectformat\0"
            "status.showuntrackedfiles\0diff.orderfile\0diff.algorithm\0diff.colormoved\0color.ui\0color.diff\0"
            "core.bigfilethreshold\0core.abbrev\0core.quotepath\0core.symlinks\0";
        int option = source_word_index(key, keys);
        switch (option) {
        case -1:
            if (!strncmp(key, "filter.", 7) && value && *value &&
                source_word_index(strrchr(key, '.') + 1, "clean\0smudge\0process\0") >= 0)
                return false;
            if (!merge && !strcmp(key, merge_key))
                merge = value ? value : "";
            if (!strcmp(key, remote_key))
                remote = value;
            if ((!strcmp(key, "diff.renames") || !strcmp(key, "status.renames")) && value &&
                source_word_index_ci(value, "copy\0copies\0") >= 0)
                copies = true;
            if (!strncmp(key, "diff.", 5))
                native_diff = false;
            break;
        case 0: cfg.file_mode = source_config_parse_bool(value, true); break;
        case 1: cfg.ignore_case = source_config_parse_bool(value, true); break;
        case 2: cfg.sparse_checkout = source_config_parse_bool(value, true); break;
        case 3: cfg.autocrlf = source_config_parse_bool(value, true); break;
        case 4: cfg.has_fsmonitor = source_config_parse_bool(value, true); break;
        case 5: excludes = value; break;
        case 6: attributes = value && *value; break;
        case 7: cfg.has_reftable = !value || !source_str_eq_ci(value, "files"); break;
        case 8: {
            int alg = value ? source_word_index_ci(value, "sha1\0sha256\0") : -1;
            if (alg < 0)
                return false;
            cfg.hash_alg = alg ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
            break;
        }
        case 9:
            if (value && !strcmp(value, "all"))
                untracked = UNTRACKED_ALL;
            else if (value && !strcmp(value, "normal"))
                untracked = UNTRACKED_NORMAL;
            else {
                int show = source_parse_git_bool(value, false);
                untracked = show < 0 ? 0 : show ? UNTRACKED_NORMAL : UNTRACKED_NO;
            }
            break;
        case 10: default_order = native_diff = false; break;
        case 11:
        case 12:
            native_diff &= value && source_word_index_ci(value, option == 11 ? "default\0myers\0" :
                "no\0default\0plain\0blocks\0zebra\0dimmed-zebra\0") >= 0;
            break;
        case 13:
        case 14:
            native_diff &= value && (source_word_index_ci(value, "auto\0never\0") >= 0 ||
                                     !source_parse_git_bool(value, false));
            break;
        case 15: native_diff = false; break;
        case 16: native_diff &= value && source_str_eq_ci(value, "auto"); break;
        case 17: cfg.quote_path = source_config_parse_bool(value, false); native_diff &= cfg.quote_path; break;
        case 18: cfg.symlinks = source_config_parse_bool(value, true); break;
        default: return false;
        }
        if (value)
            value[-1] = '\n';
    }
    ahead = behind = 0;
    tracking = merge ? track_branch(list, remote, merge) : "";
    return untracked && !cfg.sparse_checkout && !cfg.autocrlf && !cfg.has_fsmonitor &&
           !cfg.has_reftable && !attributes && (!excludes || !*excludes || remember_config_path(root, excludes));
}

static SOURCE_COLD bool remember_files(const char *dir, const char *names) {
    for (; *names; names += strlen(names) + 1)
        if (!remember(dir, names))
            return false;
    return true;
}

static SOURCE_COLD bool metadata(void) {
    const char *git = repo.git_dir, *common = repo.common_dir, *home = getenv("HOME");
    char ref[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    struct stat st;
    const char *attrs = remember(common, "info/attributes");
    if (!attrs || !raw_attributes(attrs) || !raw_attributes(".gitattributes") ||
        !remember_files(git, "HEAD\0config.worktree\0") ||
        !remember_files(common, "config\0packed-refs\0info/exclude\0") ||
        !remember_files(root, ".git\0.gitignore\0") || (home && !remember(home, ".gitconfig")) ||
        (source_joined_stat(common, "reftable", &st, true) && S_ISDIR(st.st_mode)))
        return false;
    if (source_read_head_symref(git, branch, sizeof(branch), ref, sizeof(ref)) ?
        !remember(common, ref) : *ref != 0)
        return false;
    for (const char *name = "ignore\0attributes\0config\0"; *name; name += strlen(name) + 1)
        if (source_xdg_git_path(name, file, sizeof(file)) &&
            (!remember(root, file) || (*name == 'a' && !raw_attributes(file))))
            return false;
    return true;
}

static char worktree_status(Path *p, const struct stat *st) {
    const source_index_entry *e = p->entry;
    p->work_mode = S_ISLNK(st->st_mode) ? 0120000 :
                   (!cfg.file_mode && S_ISREG(e->mode)) || (!cfg.symlinks && S_ISLNK(e->mode)) ? e->mode :
                   st->st_mode & 0100 ? 0100755 : 0100644;
    if (source_index_entry_is_certifiable(e, &idx.index_mtime) &&
        source_index_entry_matches_stat(e, st, true, true))
        return ' ';
    source_oid oid;
    if (S_ISLNK(st->st_mode)) {
        if (e->mode != 0120000)
            return 'T';
        char target[SOURCE_PATH_MAX];
        ssize_t n = readlink(e->path, target, sizeof(target));
        if (n < 0 || (size_t)n == sizeof(target) ||
            source_hash_git_object(cfg.hash_alg, "blob", target, (size_t)n, false, &oid))
            return 0;
    } else {
        if (!S_ISREG(st->st_mode))
            return S_ISFIFO(st->st_mode) && S_ISREG(e->mode) ? 'M' : 0;
        if (e->mode == 0120000 && cfg.symlinks)
            return 'T';
        if (cfg.file_mode && ((e->mode ^ st->st_mode) & 0100))
            return 'M';
        if (source_hash_blob_at(AT_FDCWD, e->path, cfg.hash_alg, (uint64_t)st->st_size, false, &oid))
            return 0;
    }
    if (source_oid_eq(&oid, &e->oid))
        return ' ';
    return raw_blobs || S_ISLNK(st->st_mode) ? 'M' : 0;
}

static pthread_mutex_t lock;

static void track_links(Path *p, const struct stat *st) {
    if (st->st_nlink > 1 && !p->linked) {
        pthread_mutex_lock(&lock);
        p->linked = true;
        p->recheck = links;
        links = p;
        pthread_mutex_unlock(&lock);
    }
}

typedef struct {
    _Atomic size_t next;
    Path *dirs;
    source_diff diff;
    bool have_head;
} Scan;

static bool directory_matches(const Path *p) {
#ifdef __APPLE__
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .dirattr = ATTR_DIR_ENTRYCOUNT};
    struct { uint32_t size, count; } value;
    return cfg.ignore_case && !getattrlist(*p->name ? p->name : ".", &attrs, &value, sizeof(value), FSOPT_NOFOLLOW) &&
           value.size == sizeof(value) && value.count == p->children;
#else
    (void)p;
    return false;
#endif
}

static bool read_head(source_diff *diff) {
    source_oid tree;
    source_odb odb;
    int rc = source_refs_read_head(repo.git_dir, repo.common_dir, cfg.hash_alg, &head_oid, NULL, 0);
    if (rc == SOURCE_ERR_NOTFOUND && *branch) {
        head_oid.len = 0;
        idx.has_root_tree = false;
        return true;
    }
    if (rc || source_odb_prepare(&odb, repo.common_dir, cfg.hash_alg))
        return false;
    bool ok = !source_refs_commit_tree(&odb, &head_oid, &tree, NULL, NULL) &&
              !source_tree_diff(&odb, &tree, idx.has_root_tree ? &idx.root_tree_oid : NULL, NULL, diff);
    source_odb_close(&odb);
    return ok;
}

static void *scan_paths(void *arg) {
    Scan *scan = arg;
    for (;;) {
        size_t i = atomic_fetch_add_explicit(&scan->next, 1, memory_order_relaxed);
        if (i >= buckets)
            return NULL;
        if (!i)
            scan->have_head = read_head(&scan->diff);
        for (Path *p = table[i]; p; p = p->next) {
            struct stat st;
            char y;
            if (p->children) {
                if (!directory_matches(p)) {
                    pthread_mutex_lock(&lock);
                    p->modified = scan->dirs;
                    scan->dirs = p;
                    pthread_mutex_unlock(&lock);
                }
                continue;
            }
            if (lstat(p->name, &st)) {
                const char *base = strrchr(p->name, '/');
                if (errno != ENOENT || !strcmp(base ? base + 1 : p->name, ".gitattributes"))
                    return arg;
                y = 'D';
            } else {
                track_links(p, &st);
                y = worktree_status(p, &st);
                if (!y)
                    return arg;
                if (y == ' ')
                    continue;
            }
            pthread_mutex_lock(&lock);
            bool ok = mark(p, ' ', y);
            pthread_mutex_unlock(&lock);
            if (!ok)
                return arg;
        }
    }
}

static bool staged(const source_diff *diff) {
    bool added = false, deleted = false;
    size_t i = 0, j = 0;
    while (i < diff->count || (!idx.has_root_tree && j < idx.count)) {
        const source_index_entry *a = i < diff->count ? &diff->items[i].before : NULL;
        const source_index_entry *b;
        if (idx.has_root_tree) {
            b = &diff->items[i++].after;
            if (!a->mode)
                a = NULL;
            if (!b->mode)
                b = NULL;
        } else {
            b = j < idx.count ? &idx.entries[j] : NULL;
            int cmp = !a ? 1 : !b ? -1 : strcmp(a->path, b->path);
            if (cmp <= 0)
                i++;
            else
                a = NULL;
            if (cmp >= 0)
                j++;
            else
                b = NULL;
        }
        if (a && b && a->mode == b->mode && source_oid_eq(&a->oid, &b->oid))
            continue;
        added |= !a;
        deleted |= !b;
        if (a && a->mode == 0160000)
            return false;
        const char *name = a ? a->path : b->path;
        Path *p = lookup(name);
        char x = !a ? 'A' : !b ? 'D' : ((a->mode ^ b->mode) & 0170000) ? 'T' : 'M';
        if (!p || strcmp(p->name, name) || p->x == '?' || !mark(p, x, p->y))
            return false;
        if (a) {
            p->before = source_arena_alloc(&arena, sizeof(*a), _Alignof(source_index_entry));
            if (!p->before)
                return false;
            *p->before = *a;
        }
    }
    detect_renames = added && (deleted || copies);
    return true;
}

static bool check_ignored(const source_buf *unknown);

static bool add_unknown(Path *p, source_buf *unknown) {
    return *p->name != ':' && !append_name(unknown, p->name) && mark(p, '?', '?');
}

static Path *parent_dir(const Path *p) {
    size_t n = strlen(p->name);
    if (n && p->name[n - 1] == '/')
        n--;
    while (n && p->name[n - 1] != '/')
        n--;
    return lookup_n(p->name, n, false);
}

static bool extras(Path *dir, source_buf *unknown) {
    char name[SOURCE_PATH_MAX];
    DIR *d;
    for (;;) {
        if (!dir)
            return false;
        if (dir->inspected)
            return true;
        dir->inspected = true;
        size_t len = source_path_trim_len(dir->name);
        if (len >= sizeof(name))
            return false;
        memcpy(name, dir->name, len);
        name[len] = 0;
        d = source_opendir_at(AT_FDCWD, len ? name : ".");
        if (d)
            break;
        if (errno != ENOENT || !*dir->name)
            return false;
        dir = parent_dir(dir);
    }
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) {
            ok = !errno;
            break;
        }
        if (source_is_dot_dir(ent->d_name) || (!*dir->name && !strcmp(ent->d_name, ".git")))
            continue;
        int n = snprintf(name, sizeof(name), "%s%s", dir->name, ent->d_name);
        if (n < 0 || (size_t)n + 1 >= sizeof(name)) {
            ok = false;
            break;
        }
        if (ent->d_type == DT_DIR) {
            name[n++] = '/';
            name[n] = 0;
        }
        Path *p = lookup_n(name, (size_t)n, true);
        if (!p || p->entry || p->children || p->slot) {
            ok = p != NULL;
            continue;
        }
        if (ent->d_type == DT_UNKNOWN)
            ok = false;
        else if (ent->d_type == DT_REG || ent->d_type == DT_LNK || ent->d_type == DT_DIR)
            ok = add_unknown(p, unknown);
    }
    closedir(d);
    return ok;
}

static bool collect(Scan *scan, source_buf *unknown) {
    for (Path *dir = scan->dirs; dir; dir = dir->modified)
        if (!extras(dir, unknown))
            return false;
    for (Path *p = modified; p; p = p->modified)
        if (p->y == 'D' && !extras(parent_dir(p), unknown))
            return false;
    if (unknown->len && !check_ignored(unknown))
        return false;
    for (size_t i = 0; i < count; i++) {
        Path *p = dirty[i];
        if (p->x != '?' || p->name[strlen(p->name) - 1] != '/')
            continue;
        for (size_t j = count; j; j--)
            if (dirty[j - 1]->x == '?')
                mark(dirty[j - 1], ' ', ' ');
        source_buf_reset(unknown);
        const char *args[] = {"ls-files", "--others", "--exclude-standard", "-z", NULL};
        if (source_run_git_capture(NULL, args, true, unknown))
            return false;
        for (size_t j = 0; j < unknown->len;) {
            const char *name = unknown->data + j;
            size_t n = strlen(name);
            if (!mark(lookup(name), '?', '?') || (name[n - 1] == '/' && !remember(name, ".git")))
                return false;
            j += n + 1;
        }
        break;
    }
    return staged(&scan->diff);
}

static bool preload(const char *index_path, source_buf *list) {
    Stamp *before = stamps;
    if (!source_config_list(list) || !parse_config(list))
        return false;
    absent.oid.len = (uint8_t)source_oid_rawsz(cfg.hash_alg);
    int rc = source_index_read(index_path, cfg.hash_alg, &idx);
    if ((rc && rc != SOURCE_ERR_NOTFOUND) || idx.has_split_or_sparse || idx.has_unmerged)
        return false;
    buckets = idx.count * 2 + 1021;
    table = calloc(buckets, sizeof(*table));
    if (!table)
        return false;
    Path *top = lookup("");
    if (!top)
        return false;
    top->children = 1;
    for (size_t i = 0; i < idx.count; i++) {
        source_index_entry *e = &idx.entries[i];
        if (e->mode == 0160000 || e->ext_flags || (e->flags & SOURCE_CE_VALID))
            return false;
        Path *p = lookup_n(e->path, e->path_len, true);
        if (!p || p->entry)
            return false;
        p->entry = e;
        for (size_t j = e->path_len;; j--) {
            if (j && p->name[j - 1] != '/')
                continue;
            Path *parent = lookup_n(p->name, j, true);
            if (!parent)
                return false;
            if (parent->children++)
                break;
            char path[SOURCE_PATH_MAX];
            if (source_path_join(path, sizeof(path), parent->name, ".gitattributes") ||
                !raw_attributes(path))
                return false;
        }
    }
    Scan scan = {0};
    pthread_t workers[8];
    size_t started = 0;
    while (started < 8 && idx.count >= 1024 * started &&
           !pthread_create(&workers[started], NULL, scan_paths, &scan))
        started++;
    source_buf check = {0};
    bool ok = stamps == before || (source_config_list(&check) && check.len == list->len &&
                                   (!check.len || !memcmp(check.data, list->data, check.len)));
    source_buf_free(&check);
    if (scan_paths(&scan))
        ok = false;
    while (started) {
        void *failed;
        if (pthread_join(workers[--started], &failed) || failed)
            ok = false;
    }
    source_buf_reset(list);
    ok = ok && scan.have_head && collect(&scan, list);
    source_diff_free(&scan.diff);
    return ok;
}

static SOURCE_COLD bool snapshot(void) {
    clear_snapshot();
    stamps = NULL;
    native_diff = raw_blobs = true;
    if (source_repo_discover(NULL, &repo) || strcmp(repo.top_level, root))
        return false;
    const char *index_path = remember(repo.git_dir, "index");
    if (!index_path || !metadata())
        return false;
    source_buf b = {0};
    bool ok = preload(index_path, &b);
    transient = pass = 0;
    source_buf_free(&b);
    return ok;
}

static source_buf pending;
static bool lost, rebuild;

void status_event(const char *path, int directory) {
    if (path && !strncmp(path, ".git/", 5))
        return;
    const char *base = path ? strrchr(path, '/') : NULL;
    pthread_mutex_lock(&lock);
    if (!path || pending.len > 8388608)
        lost = true;
    else if (directory || !strcmp(base ? base + 1 : path, ".git") || strstr(path, ".gitignore") ||
             strstr(path, ".gitattributes"))
        rebuild = true;
    else if (!rebuild && append_name(&pending, path))
        lost = true;
    pthread_mutex_unlock(&lock);
}

static bool refresh(Path *p, source_buf *unknown) {
    if (!p)
        return false;
    if (p->refreshed == pass)
        return true;
    if (!p->refreshed && !p->entry && p->x == ' ')
        transient++;
    p->refreshed = pass;
    const char *name = p->name;
    struct stat st;
    if (!p->entry && p->x != ' ' && p->x != '?')
        return false;
    if (lstat(name, &st)) {
        if (errno != ENOENT)
            return false;
        return mark(p, p->entry ? p->x : ' ', p->entry ? 'D' : ' ');
    }
    if (!p->entry) {
        if (S_ISDIR(st.st_mode))
            return false;
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
            return mark(p, ' ', ' ');
        return add_unknown(p, unknown);
    }
    track_links(p, &st);
    char y = worktree_status(p, &st);
    return y && mark(p, p->x, y);
}

static bool refresh_event(const char *name, source_buf *unknown, bool *reset) {
    for (const char *s = strchr(name, '/'); s; s = strchr(s + 1, '/')) {
        Path *parent = lookup_n(name, (size_t)(s + 1 - name), false);
        if (parent && parent->x == '?')
            return true;
    }
    Path *p = lookup(name);
    if (cfg.ignore_case && p && !p->entry) {
        size_t len = strlen(name);
        for (Path *q = *path_bucket(name, len); q; q = q->next) {
            if (q != p && q->x == '?' && source_str_eq_ci_n(name, len, q->name)) {
                *reset = true;
                return true;
            }
        }
    }
    return refresh(p, unknown);
}

static bool check_ignored(const source_buf *unknown) {
    source_buf ignored = {0};
    bool ok = source_check_ignore(unknown, &ignored);
    for (size_t i = 0; ok && i < ignored.len; i += strlen(ignored.data + i) + 1)
        ok = mark(lookup(ignored.data + i), ' ', ' ');
    source_buf_free(&ignored);
    return ok;
}

static bool reconcile(void) {
    pthread_mutex_lock(&lock);
    source_buf events = pending;
    pending = (source_buf){0};
    bool failed = lost, reset = rebuild;
    rebuild = false;
    pthread_mutex_unlock(&lock);
    bool ok = !failed;
    enum { MAX_TRANSIENT = 4096 };
    source_buf unknown = {0};
    pass++;
    reset = reset || !table || !pass || !current();
    for (Path *p = links; ok && !reset && p; p = p->recheck)
        ok = refresh(p, &unknown);
    for (size_t i = 0; ok && !reset && transient < MAX_TRANSIENT && i < events.len;
         i += strlen(events.data + i) + 1)
        ok = refresh_event(events.data + i, &unknown, &reset);
    if (ok && (reset || transient >= MAX_TRANSIENT))
        ok = snapshot();
    else if (ok && unknown.len)
        ok = check_ignored(&unknown);
    source_buf_free(&unknown);
    source_buf_free(&events);
    return ok && current();
}

static int compare(const void *a, const void *b) {
    const Path *p = *(Path *const *)a, *q = *(Path *const *)b;
    if ((p->x == '?') != (q->x == '?'))
        return p->x == '?' ? 1 : -1;
    return strcmp(p->name, q->name);
}

static bool patch(source_buf *out) {
    enum { MAX_FILES = 16 };
    Path *paths[MAX_FILES];
    const source_index_entry *entries[MAX_FILES];
    size_t n = 0;
    for (Path *p = modified; p; p = p->modified) {
        if (n == MAX_FILES || p->y != 'M' || !p->entry)
            return false;
        paths[n++] = p;
    }
    qsort(paths, n, sizeof(*paths), compare);
    for (size_t i = 0; i < n; i++)
        entries[i] = paths[i]->entry;
    return source_diff_patch(out, repo.common_dir, cfg.hash_alg, entries, n);
}

static bool record_v2(source_buf *out, const Path *p, const char *name, char end) {
    if (p->x == '?') {
        if (source_buf_append(out, "? ", 2))
            return false;
    } else {
        const source_index_entry *index = p->entry ? p->entry : &absent;
        const source_index_entry *head = p->before ? p->before : p->x == 'A' ? &absent : index;
        char h[65], i[65];
        source_oid_to_hex(&head->oid, h);
        source_oid_to_hex(&index->oid, i);
        if (source_buf_appendf(out, "1 %c%c N... %06o %06o %06o %s %s ",
                               p->x == ' ' ? '.' : p->x, p->y == ' ' ? '.' : p->y,
                               head->mode, index->mode, p->y == 'D' ? 0 : p->work_mode, h, i))
            return false;
    }
    return source_append_path(out, name, end, cfg.quote_path);
}

static bool render(char mode, source_buf *out) {
    if (mode == 'u') {
        if (!modified || (native_diff && patch(out)))
            return true;
        source_buf_reset(out);
        mode = 'd';
    }
    bool names = mode == 'l';
    if (names && modified && modified->modified && !default_order)
        return false;
    if (mode == 'd' || (names && (!modified || !modified->modified))) {
        for (Path *p = modified; p; p = p->modified)
            if (append_name(out, p->name))
                return false;
        return true;
    }
    bool v2 = !names && (mode & V2);
    char end = mode & NUL ? 0 : '\n';
    if (!names) {
        if (detect_renames && !(mode & NO_RENAMES))
            return false;
        if (mode & BRANCH) {
            char hex[65];
            source_oid_to_hex(&head_oid, hex);
            if (source_buf_appendf(out, "# branch.oid %s%c# branch.head %s%c",
                *hex ? hex : "(initial)", end, *branch ? branch : "(detached)", end) ||
                (!tracking || (*tracking && !branch_status(out, end))))
                return false;
        }
        mode &= 3;
    }
    if (!ordered && count > 1) {
        qsort(dirty, count, sizeof(*dirty), compare);
        for (size_t i = 0; i < count; i++)
            dirty[i]->slot = i + 1;
    }
    ordered = true;
    Path *previous = NULL;
    for (size_t i = 0; i < count; i++) {
        Path *p = dirty[i];
        if (names) {
            if (p->link && append_name(out, p->name))
                return false;
            continue;
        }
        if (p->x == '?') {
            if (!mode)
                mode = untracked;
            if (mode == UNTRACKED_NO)
                continue;
            if (mode != UNTRACKED_ALL) {
                for (const char *s = strchr(p->name, '/'); s; s = strchr(s + 1, '/')) {
                    Path *dir = lookup_n(p->name, (size_t)(s + 1 - p->name), true);
                    if (!dir)
                        return false;
                    if (!dir->children) {
                        p = dir;
                        break;
                    }
                }
                if (p == previous)
                    continue;
                previous = p;
            }
        }
        if (v2) {
            if (!record_v2(out, dirty[i], p->name, end))
                return false;
            continue;
        }
        for (const unsigned char *s = (const unsigned char *)p->name; end && *s; s++)
            if (*s <= 32 || *s >= 127 || *s == '"' || *s == '\\')
                return false;
        const char prefix[] = {dirty[i]->x, dirty[i]->y, ' '};
        if (source_buf_append(out, prefix, sizeof(prefix)) || append_name(out, p->name))
            return false;
    }
    return true;
}

static SOURCE_COLD bool private_dir(const char *dir, uid_t owner) {
    struct stat st;
    if (lstat(dir, &st)) {
        if (errno != ENOENT || (mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st))
            return false;
    }
    return S_ISDIR(st.st_mode) && st.st_uid == owner && !(st.st_mode & 077);
}

static bool peer_ok(int fd) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC))
        return false;
#ifdef __linux__
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) && len == sizeof(peer) &&
           peer.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#endif
}

static volatile sig_atomic_t stopping;

static SOURCE_COLD void stop_service(int sig) {
    stopping = sig;
}

static bool bound_socket(const char *path, const struct stat *bound) {
    struct stat st;
    return !lstat(path, &st) && st.st_dev == bound->st_dev && st.st_ino == bound->st_ino;
}

enum { LISTENER = 3 };

static bool wait_ready(const char *path, const struct stat *bound, int removed) {
    struct pollfd fds[] = {{LISTENER, POLLIN, 0}, {removed, POLLIN, 0}};
    double deadline = source_now_ms() + 300000;
    while (!stopping) {
        double left = deadline - source_now_ms();
        if (left <= 0)
            break;
        int n = poll(fds, 2, left >= 200 ? 200 : (int)left);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || stopping || fds[1].revents || !bound_socket(path, bound) || access(root, F_OK))
            break;
        if (n)
            return (fds[0].revents & POLLIN) != 0;
    }
    return false;
}

_Noreturn static void serve_status(const char *runtime, const char *socket_path, const struct stat *bound) {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    signal(SIGPIPE, SIG_IGN);
#ifdef __APPLE__
    int git = open(".git", O_EVTONLY | O_CLOEXEC);
    int removed = kqueue();
    struct kevent event;
    EV_SET(&event, (uintptr_t)git, EVFILT_VNODE, EV_ADD, NOTE_DELETE | NOTE_RENAME, 0, NULL);
    bool watching = git >= 0 && removed >= 0 && !fcntl(removed, F_SETFD, FD_CLOEXEC) &&
                    !kevent(removed, &event, 1, NULL, 0, NULL);
#else
    int removed = inotify_init1(IN_CLOEXEC);
    bool watching = removed >= 0 && inotify_add_watch(removed, ".git", IN_DELETE_SELF | IN_MOVE_SELF) >= 0;
#endif
    const char *cleanup = NULL;
    bool ready = watching && monitor_start(root, runtime, &cleanup);
    while (ready && wait_ready(socket_path, bound, removed)) {
        int fd = accept(LISTENER, NULL, NULL);
        if (fd < 0)
            break;
        char mode;
        source_buf out = {0};
        struct timeval timeout = {.tv_sec = 1};
        bool timed = !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        timeout.tv_sec = 5;
        if (timed && !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) &&
            peer_ok(fd) && read(fd, &mode, 1) == 1) {
            ready = !table || !monitor_flush();
#ifdef __APPLE__
            if (!ready && !cleanup)
                ready = monitor_start(root, runtime, &cleanup);
#endif
            ready = ready && reconcile();
            if (ready && render(mode, &out) && !source_write_all(fd, &out.len, sizeof(out.len)))
                source_write_all(fd, out.data, out.len);
        }
        source_buf_free(&out);
        close(fd);
    }
    if (bound_socket(socket_path, bound))
        unlink(socket_path);
    if (cleanup)
        rmdir(cleanup);
    _exit(0);
}

static SOURCE_COLD void close_inherited(void) {
#ifdef __linux__
    if (close_range(LISTENER + 1, ~0U, 0))
        _exit(1);
#else
    DIR *dir = opendir("/dev/fd");
    if (!dir)
        _exit(1);
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry)
            break;
        int fd = atoi(entry->d_name);
        if (fd > LISTENER && fd != dirfd(dir))
            close(fd);
    }
    if (errno || closedir(dir))
        _exit(1);
#endif
}

static SOURCE_COLD int launch(const struct sockaddr_un *addr, const char *runtime) {
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;
    unlink(addr->sun_path);
    struct stat bound;
    if (bind(listener, (const struct sockaddr *)addr, sizeof(*addr)) ||
        lstat(addr->sun_path, &bound) || listen(listener, 64)) {
        close(listener);
        return -1;
    }
    pid_t pid = fork();
    if (!pid) {
        if (setsid() < 0 || dup2(listener, LISTENER) < 0 || fcntl(LISTENER, F_SETFD, FD_CLOEXEC))
            _exit(1);
        close_inherited();
        int null = open("/dev/null", O_RDWR);
        for (int i = 0; i < 3; i++)
            if (dup2(null, i) < 0)
                _exit(1);
        if (null > LISTENER)
            close(null);
        struct sigaction action = {.sa_handler = stop_service};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL))
            _exit(1);
        serve_status(runtime, addr->sun_path, &bound);
    }
    close(listener);
    return pid < 0 ? -1 : 0;
}

static int connect_status(const char *dir, const char *name) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (source_path_join(addr.sun_path, sizeof(addr.sun_path), dir, name))
        return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int guard = -1;
    bool ok = false;
    for (int attempt = 0;; attempt++) {
        if (!connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
            ok = true;
            break;
        }
        if (attempt == 2 || (errno != ENOENT && errno != ECONNREFUSED))
            break;
        if (!attempt) {
            guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            if (guard < 0 || flock(guard, LOCK_EX))
                break;
        } else if (launch(&addr, dir))
            break;
    }
    if (guard >= 0)
        close(guard);
    if (ok && peer_ok(fd))
        return fd;
    close(fd);
    return -1;
}

static bool query(char mode, source_buf *out) {
    if (!getcwd(root, sizeof(root)) || access(".git", F_OK))
        return false;
    char dir[64], hex[65];
    uid_t owner = geteuid();
    snprintf(dir, sizeof(dir), "/tmp/source-status-%u", (unsigned)owner);
    struct stat st;
    if (!private_dir(dir, owner))
        return false;
    source_oid key;
    source_hash_ctx hash;
    source_hash_init(&hash, SOURCE_HASH_SHA256, false);
    const char *identity[] = {raw_paths ? "status-v6-raw" : "status-v6", root, getenv("HOME"), getenv("XDG_CONFIG_HOME"),
                              getenv("GIT_CONFIG_NOSYSTEM")};
    for (size_t i = 0; i < sizeof(identity) / sizeof(*identity); i++) {
        const char *s = identity[i] ? identity[i] : "";
        source_hash_update(&hash, s, strlen(s) + 1);
    }
    if (stat(".", &st))
        return false;
    source_hash_update(&hash, &st.st_dev, sizeof(st.st_dev));
    source_hash_update(&hash, &st.st_ino, sizeof(st.st_ino));
    if (source_hash_final(&hash, &key))
        return false;
    source_oid_to_hex(&key, hex);
    hex[32] = 0;
    int fd = connect_status(dir, hex);
    if (fd < 0)
        return false;
    size_t n;
    bool ok = send(fd, &mode, 1, MSG_NOSIGNAL) == 1 &&
              recv(fd, &n, sizeof(n), MSG_WAITALL) == sizeof(n) && n < 67108864;
    if (ok && n)
        ok = !source_buf_reserve(out, n) && recv(fd, out->data, n, MSG_WAITALL) == (ssize_t)n &&
             (!out->data[n - 1] || ((mode == 'u' || (mode < 64 && (mode & V2))) && out->data[n - 1] == '\n'));
    close(fd);
    if (ok)
        out->len = n;
    return ok;
}

static int write_output(const source_buf *out) {
    return source_write_all(STDOUT_FILENO, out->data, out->len) != 0;
}

static SOURCE_COLD int show_status(source_buf *out, bool json, const char *path, bool nul) {
    source_buf records = {0};
    int rc = 1;
    for (size_t i = 0; i < out->len;) {
        char *r = out->data + i;
        size_t n = strlen(r) + 1;
        if (n < 5)
            goto done;
        i += n;
        if (!json) {
            if (path && !source_path_is_within(path, r + 3))
                continue;
            if (!nul)
                r[n - 1] = '\n';
            if (source_buf_append(&records, r, n))
                goto done;
            continue;
        }
        if (source_buf_appendf(&records, "%s{\"status\":\"%.2s\",\"path\":", records.len ? "," : "[", r))
            goto done;
        source_json_append_escaped(&records, r + 3);
        if (strchr("RC", r[0]) || strchr("RC", r[1])) {
            if (i >= out->len)
                goto done;
            source_json_append_kv(&records, ",\"from\":", out->data + i);
            i += strlen(out->data + i) + 1;
        }
        if (source_buf_append_ch(&records, '}'))
            goto done;
    }
    if (!json || !source_buf_append_str(&records, records.len ? "]\n" : "[]\n"))
        rc = write_output(&records);
done:
    source_buf_free(&records);
    return rc;
}

static SOURCE_COLD int run_diff(char **args, source_buf *out, bool names) {
    if (!out->len)
        return 0;
    size_t n = 0;
    for (size_t i = 0; i < out->len; i++) {
        unsigned char c = (unsigned char)out->data[i];
        if (!c)
            n++;
        else if (c < 32 || c >= 127 || c == '"' || c == '\\')
            names = false;
    }
    if (names) {
        for (size_t i = 0; i < out->len; i++)
            if (!out->data[i])
                out->data[i] = '\n';
        return write_output(out);
    }
    char **v = calloc(n + 7, sizeof(*v));
    if (!v)
        return -1;
    v[0] = "git";
    v[1] = "--no-optional-locks";
    v[2] = "--literal-pathspecs";
    v[3] = "diff";
    size_t j = 4;
    if (args[1])
        v[j++] = args[1];
    v[j++] = "--";
    for (size_t i = 0; i < out->len; i += strlen(out->data + i) + 1)
        v[j++] = out->data + i;
    execvp("git", v);
    free(v);
    return -1;
}

static SOURCE_COLD bool safe_config(void) {
    return !source_env_any("GIT_INDEX_FILE\0GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_ATTR_SOURCE\0GIT_CONFIG\0"
                           "GIT_CONFIG_GLOBAL\0GIT_CONFIG_SYSTEM\0GIT_CONFIG_PARAMETERS\0GIT_GRAFT_FILE\0GIT_SHALLOW_FILE\0") &&
           source_safe_config_keys(false);
}

static SOURCE_COLD bool safe_pair(const char *key, const char *value, bool switching) {
    if (!key || !value)
        return false;
    int field = source_word_index_ci(key, "gc.auto\0maintenance.auto\0core.hooksPath\0core.lockfilePid\0"
                                          "core.fsmonitor\0core.quotepath\0");
    if (switching) {
        static const char values[][sizeof("/dev/null")] = {"0", "false", "/dev/null", "true", "false", "false"};
        return field >= 0 && !strcmp(value, values[field]);
    }
    switch (field) {
    case 0: return !strcmp(value, "0");
    case 1: return source_str_eq_ci(value, "false");
    case 2: return !strcmp(value, "/dev/null");
    case 3: return source_word_index_ci(value, "0\0" "1\0true\0false\0") >= 0;
    case 4:
        if (!*value) return true;
        __attribute__((fallthrough));
    case 5: return source_word_index_ci(value, "0\0false\0no\0off\0") >= 0;
    default: return false;
    }
}

static SOURCE_COLD int config_count(bool switching) {
    const char *s = getenv("GIT_CONFIG_COUNT");
    if (!s)
        return 0;
    if (switching)
        return *s >= '0' && *s <= '6' && !s[1] ? *s - '0' : -1;
    if (!*s || s[strspn(s, "0123456789")])
        return -1;
    long n = strtol(s, NULL, 10);
    return n <= 64 ? (int)n : -1;
}

static SOURCE_COLD void config_names(int i, char *key, char *value) {
    snprintf(key, 32, "GIT_CONFIG_KEY_%d", i);
    snprintf(value, 32, "GIT_CONFIG_VALUE_%d", i);
}

SOURCE_COLD bool source_safe_config_keys(bool switching) {
    int n = config_count(switching);
    for (int i = 0; i < n; i++) {
        char key[32], value[32];
        config_names(i, key, value);
        const char *name = getenv(key);
        if (!safe_pair(name, getenv(value), switching))
            return false;
        raw_paths |= source_str_eq_ci(name, "core.quotepath");
    }
    return n >= 0;
}

static SOURCE_COLD void number_parameters(char *p) {
    int n = config_count(false);
    if (n < 0)
        return;
    while (*p) {
        char key[32], value[32];
        size_t len = strcspn(p, " \t");
        if (n == 64 || len < 4 || *p != '\'' || p[len - 1] != '\'')
            return;
        char *pair = p + 1;
        p[len - 1] = 0;
        char *eq = strchr(pair, '=');
        if (!eq)
            return;
        if (eq > pair && eq[-1] == '\'' && eq[1] == '\'') {
            eq[-1] = 0;
            eq += 2;
        } else
            *eq++ = 0;
        if (!safe_pair(pair, eq, false))
            return;
        config_names(n++, key, value);
        if (setenv(key, pair, 1) || setenv(value, eq, 1))
            return;
        p += len;
        p += strspn(p, " \t");
    }
    char total[16];
    snprintf(total, sizeof(total), "%d", n);
    if (!setenv("GIT_CONFIG_COUNT", total, 1))
        unsetenv("GIT_CONFIG_PARAMETERS");
}

SOURCE_COLD int main(int argc, char **argv) {
    arena.default_block_size = 65536;
    if (pthread_mutex_init(&lock, NULL))
        return 128;
    int i = 1;
    while (i < argc && !strncmp(argv[i], "-C", 2)) {
        const char *dir = argv[i] + 2;
        if (!*dir)
            dir = argv[++i];
        if (!dir)
            return 129;
        if (*dir && chdir(dir)) {
            fprintf(stderr, "fatal: cannot change to '%s': %s\n", dir, strerror(errno));
            return 128;
        }
        i++;
    }
    if (i >= argc)
        return 129;
    char **args = argv + i;
    enum { STATUS, DIFF, TREE, FILES };
    int command = source_word_index(*args,
        "status\0diff\0diff-tree\0ls-files\0rev-list\0log\0merge-base\0rev-parse\0symbolic-ref\0show-ref\0check-ref-format\0");
    if (command < 0)
        return source_fetch_main(argc - i + 1, args - 1);
    bool tree = command == TREE;
    bool diff = tree || command == DIFF, json = false, fast = true;
    const char *params = getenv("GIT_CONFIG_PARAMETERS");
    if (params) {
        char *copy = strdup(params);
        if (copy)
            number_parameters(copy);
        free(copy);
    }
    if (command >= FILES) {
        int result = command == FILES ? source_cmd_ls_files(args) : source_history_main(args);
        if (result >= 0)
            return result;
        goto delegate;
    }
    if (diff) {
        if (!source_safe_config_keys(false)) goto delegate;
        int diff_result = source_diff_main(args, query, tree, raw_paths);
        if (diff_result >= 0)
            return diff_result;
        if (tree) goto delegate;
    }

    enum { SHORT = 64, V1 = 128 };
    char mode = 0;
    int flags = 0;
    const char *path = NULL;
    const char *untracked_arg = NULL;
    if (diff) {
        if (getenv("GIT_GLOB_PATHSPECS"))
            goto delegate;
        mode = 'd';
        if (args[1]) {
            int opt = source_word_index(args[1], "--stat\0--name-only\0");
            if (opt < 0 || args[2])
                goto delegate;
            if (opt) mode = 'l';
        } else if (!isatty(STDOUT_FILENO) && !source_env_any("GIT_EXTERNAL_DIFF\0GIT_DIFF_OPTS\0GIT_PAGER_IN_USE\0"))
            mode = 'u';
    } else {
        for (int j = 1; args[j]; j++) {
            if (!strcmp(args[j], "--")) {
                path = args[j + 1];
                if (json || (path && (args[j + 2] || !(flags & V1) ||
                    ((mode != UNTRACKED_ALL && mode != UNTRACKED_NO) && strchr(path, '/')) ||
                    strpbrk(path, ":*?[\\") || strstr(path, "..") || !source_path_is_safe(path, strlen(path)) ||
                    getenv("GIT_ICASE_PATHSPECS"))))
                    fast = false;
                break;
            }
            int opt = source_word_index(args[j], "--json\0-uno\0-uall\0-unormal\0--untracked-files=no\0"
                                                "--untracked-files=all\0--untracked-files=normal\0-u\0"
                                                "--short\0-s\0--porcelain\0--porcelain=v1\0"
                                                "--porcelain=v2\0--porcelain=2\0-b\0--branch\0-z\0--no-renames\0");
            if (opt < 0)
                fast = false;
            else if (!opt)
                json = true;
            else if (opt <= 7) {
                static const char modes[] = {UNTRACKED_NO, UNTRACKED_ALL, UNTRACKED_NORMAL,
                                             UNTRACKED_NO, UNTRACKED_ALL, UNTRACKED_NORMAL, UNTRACKED_ALL};
                mode = modes[opt - 1];
                untracked_arg = args[j];
            } else {
                static const unsigned char bits[] = {SHORT, SHORT, V1, V1, V2, V2, BRANCH, BRANCH, NUL, NO_RENAMES};
                flags |= bits[opt - 8];
            }
        }
        int form = flags & (SHORT | V1 | V2);
        flags &= V2 | BRANCH | NUL | NO_RENAMES;
        if (flags && (json || (form != V2 && (form != V1 || (flags & BRANCH)))))
            fast = false;
        mode |= (char)flags;
    }
    source_buf out = {0};
    if (json && !fast) {
        fputs("src status: --json does not support these options or pathspecs\n", stderr);
        return 129;
    }
    int result = -1;
    if (fast && !source_repo_env() && safe_config() && query(mode, &out)) {
        if ((!path && (flags & (V2 | NUL))) || (mode == 'u' && out.len && out.data[out.len - 1] == '\n'))
            result = write_output(&out);
        else
            result = diff ? run_diff(args, &out, mode == 'l') : show_status(&out, json, path, flags & NUL);
    }
    source_buf_free(&out);
    if (result >= 0)
        return result;
    if (json) {
        const char *v[] = {"status", "--porcelain=v1", "-z", untracked_arg, NULL};
        int rc = source_run_git_capture(NULL, v, false, &out);
        if (!rc)
            rc = show_status(&out, true, NULL, false);
        source_buf_free(&out);
        return rc;
    }
    if (!diff && !args[1]) {
        char *short_status[] = {"git", "status", "--short", NULL};
        execvp("git", short_status);
        return 127;
    }
delegate:
    args[-1] = "git";
    execvp("git", args - 1);
    return 127;
}
