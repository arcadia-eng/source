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
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *name;
    size_t len;
    bool matched;
} selection;

typedef struct {
    const char *path;
    source_index_entry *target;
    bool staged;
    char dirty;
} checkout;

typedef struct {
    bool restore, staged, worktree, move, quiet, json;
    const char *source;
    selection *paths;
    size_t npaths;
    source_repo repo;
    source_config config;
    source_config_extra extra;
    source_odb odb;
    source_oid head, commit, tree;
    source_index index;
    source_diff diff;
    source_index_entry *entries;
    size_t count;
    const char **added;
    size_t nadded;
    checkout *jobs;
    size_t njobs;
    int root, git;
    _Atomic size_t next;
    _Atomic bool failed;
} reset;

static bool parse(reset *r, int argc, char **argv) {
    r->restore = !strcmp(*argv, "restore");
    int end = 1;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) options = false;
        if (options && !strcmp(argv[i], "--json")) r->json = true;
        else argv[end++] = argv[i];
    }
    argv[end] = NULL;
    int mode = -1, i = 1;
    for (; i < end; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) {
            if (++i == end) return false;
            break;
        }
        if (r->restore) {
            if (*a != '-') break;
            if (!strcmp(a, "--worktree")) r->worktree = true;
            else if (!strcmp(a, "--staged")) r->staged = true;
            else if (a[1] && !a[1 + strspn(a + 1, "SW")]) {
                r->worktree |= strchr(a, 'W') != NULL;
                r->staged |= strchr(a, 'S') != NULL;
            } else if (!strcmp(a, "-s") || !strcmp(a, "--source")) {
                if (++i == end) return false;
                r->source = argv[i];
            } else if (!strncmp(a, "--source=", 9)) r->source = a + 9;
            else if (!strncmp(a, "-s", 2)) r->source = a + 2;
            else return false;
        } else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) r->quiet = true;
        else if (*a == '-') {
            if (mode >= 0 || (mode = source_word_index(a, "--soft\0--mixed\0--hard\0")) < 0) return false;
        } else if (!r->source) r->source = a;
        else return false;
    }
    r->npaths = (size_t)(end - i);
    if (r->restore) {
        if (!r->npaths) return false;
        if (!r->staged) r->worktree = true;
    } else {
        if (r->npaths && mode >= 0) return false;
        r->move = !r->npaths;
        r->staged = mode != 0;
        r->worktree = mode == 2;
    }
    if (!r->source && (r->staged || r->move)) r->source = "HEAD";
    if (r->source && (!*r->source || *r->source == '-' || strpbrk(r->source, "\n\r\t"))) return false;
    if (r->npaths && !(r->paths = calloc(r->npaths, sizeof(selection)))) return false;
    for (size_t j = 0; j < r->npaths; j++) {
        const char *p = argv[i++];
        while (!strncmp(p, "./", 2)) p += 2;
        size_t len = strlen(p);
        if (!len || *p == ':' || strpbrk(p, "*?[\\")) return false;
        if (p[len - 1] == '/') len--;
        if (!strcmp(p, ".")) len = 0;
        else if (!source_path_is_safe(p, len)) return false;
        r->paths[j] = (selection){p, len, false};
    }
    return true;
}

static bool eligible(reset *r) {
    source_repo *repo = &r->repo;
    source_config *cfg = &r->config;
    source_config_extra *x = &r->extra;
    char path[SOURCE_PATH_MAX];
    if (source_repo_env() || source_env_any("GIT_INDEX_FILE\0GIT_OBJECT_DIRECTORY\0GIT_ATTR_SOURCE\0GIT_CONFIG\0"
        "GIT_CONFIG_PARAMETERS\0GIT_CONFIG_COUNT\0GIT_LITERAL_PATHSPECS\0GIT_ICASE_PATHSPECS\0GIT_GLOB_PATHSPECS\0") ||
        source_repo_discover(NULL, repo) || repo->is_bare ||
        (r->npaths && (!getcwd(path, sizeof(path)) || strcmp(path, repo->top_level))) ||
        source_config_load(repo->git_dir, repo->common_dir, repo->top_level, NULL, cfg, x) ||
        x->has_worktree || x->has_invalid_config || x->has_attr_tree || x->has_onbranch_include ||
        cfg->sparse_checkout || cfg->has_reftable || cfg->has_promisor || cfg->has_fsmonitor || !cfg->symlinks ||
        (cfg->has_config_hooks && strcmp(cfg->hooks_path, "/dev/null")) ||
        (source_edit_attr_rules(repo, cfg) & SOURCE_ATTR_RULE_CHECKOUT)) return false;
    const char *states = "MERGE_HEAD\0CHERRY_PICK_HEAD\0REVERT_HEAD\0rebase-apply\0rebase-merge\0sequencer\0BISECT_LOG\0";
    for (; *states; states += strlen(states) + 1)
        if (source_joined_stat(repo->git_dir, states, NULL, false)) return false;
    const char *hooks = "hooks/reference-transaction\0hooks/post-index-change\0";
    for (; !*cfg->hooks_path && *hooks; hooks += strlen(hooks) + 1)
        if (source_path_join(path, sizeof(path), repo->common_dir, hooks) || !access(path, X_OK)) return false;
    return true;
}

static bool resolve(reset *r) {
    if (!r->source) return true;
    const char *spec = r->source;
    char name[SOURCE_PATH_MAX];
    size_t len = strlen(spec);
    if (len >= sizeof(name)) return false;
    if (!r->move && len > 7 && !strcmp(spec + len - 7, "^{tree}")) len -= 7;
    memcpy(name, spec, len);
    name[len] = 0;
    if (name[len - 1] == '^') name[len - 1] = '~';
    if (!r->move && !source_oid_from_hex(name, len, r->config.hash_alg, &r->tree)) {
        source_obj_type type;
        if (!source_odb_read_header(&r->odb, &r->tree, &type) && type == SOURCE_OBJ_TREE) return true;
    }
    return !source_refs_resolve_commitish(r->repo.git_dir, r->repo.common_dir, r->repo.top_level,
                                          &r->odb, name, &r->commit, &r->tree, NULL, 0);
}

static bool supported(const source_index_entry *e) {
    return (e->mode == 0100644 || e->mode == 0100755 || e->mode == 0120000) &&
        !e->ext_flags && !(e->flags & SOURCE_CE_VALID) && source_path_is_safe(e->path, e->path_len) &&
        !source_str_eq_ci(source_edit_leaf(e->path), ".gitmodules");
}

static bool index_attributes(reset *r, const source_index_entry *e) {
    source_obj_type type;
    uint8_t *data;
    size_t len;
    if (!S_ISREG(e->mode) || source_odb_read(&r->odb, &e->oid, &type, &data, &len)) return false;
    bool ok = type == SOURCE_OBJ_BLOB && !(source_edit_attr_blob(data, len) & SOURCE_ATTR_RULE_CHECKOUT);
    free(data);
    return ok;
}

static bool read_index(reset *r, const char *path) {
    source_index *idx = &r->index;
    int rc = source_index_read(path, r->config.hash_alg, idx);
    if (rc == SOURCE_ERR_NOTFOUND) {
        idx->version = 2;
        return true;
    }
    if (rc || !source_index_verified(idx, r->config.hash_alg)) return false;
    for (size_t i = 0; i < idx->count; i++) {
        const source_index_entry *e = idx->entries + i;
        if (!supported(e) || (i && strcmp(e[-1].path, e->path) >= 0)) return false;
        if (source_str_eq_ci(source_edit_leaf(e->path), ".gitattributes") && !index_attributes(r, e)) return false;
    }
    return true;
}

static bool selected(reset *r, const char *path) {
    bool match = !r->npaths;
    for (size_t i = 0; i < r->npaths; i++) {
        selection *s = &r->paths[i];
        if (!s->len || (!strncmp(s->name, path, s->len) && (!path[s->len] || path[s->len] == '/'))) {
            match = s->matched = true;
        }
    }
    return match;
}

static bool same(const source_index_entry *a, const source_index_entry *b) {
    return a && b && a->mode == b->mode && source_oid_eq(&a->oid, &b->oid);
}

static void smudge_racy(source_index_entry *e, const struct timespec *stamp) {
    if (e->mtime_sec > stamp->tv_sec || (e->mtime_sec == stamp->tv_sec && e->mtime_nsec >= stamp->tv_nsec))
        e->file_size = 0;
}

static bool refresh_only(const reset *r) {
    if (!r->source) return true;
    const source_index *idx = &r->index;
    if (!r->move || !r->worktree || !idx->has_root_tree || !source_oid_eq(&idx->root_tree_oid, &r->tree)) return false;
    size_t tree_size = 8 + (size_t)source_get_be32(idx->mmap_base + idx->entries_end + 4);
    return idx->entries_end + tree_size + idx->root_tree_oid.len == idx->mmap_len;
}

static bool plan_restore(reset *r) {
    source_index *idx = &r->index;
    r->jobs = calloc(idx->count + 1, sizeof(*r->jobs));
    if (!r->jobs) return false;
    for (size_t k = 0; k < r->npaths; k++) {
        const selection *s = &r->paths[k];
        size_t first = source_index_lower_bound(idx, s->name, s->len);
        bool found = false;
        for (size_t i = first; i < idx->count; i++) {
            source_index_entry *e = idx->entries + i;
            if (s->len && strncmp(e->path, s->name, s->len)) break;
            if (s->len && e->path[s->len] && e->path[s->len] != '/') continue;
            r->jobs[i].target = e;
            found = true;
        }
        if (!found) return false;
    }
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = idx->entries + i;
        if (!r->npaths || r->jobs[i].target) r->jobs[r->njobs++] = (checkout){.path = e->path, .target = e};
        else smudge_racy(e, &idx->index_mtime);
    }
    return true;
}

static bool plan(reset *r, bool refresh) {
    if (refresh) return plan_restore(r);
    source_index *idx = &r->index;
    bool cached = idx->has_root_tree;
    if (source_tree_diff(&r->odb, cached ? &idx->root_tree_oid : NULL, &r->tree, NULL, &r->diff))
        return false;
    size_t cap = idx->count + r->diff.count + 1;
    r->entries = calloc(cap, sizeof(*r->entries));
    r->jobs = calloc(cap, sizeof(*r->jobs));
    if (r->diff.count) r->added = calloc(r->diff.count, sizeof(*r->added));
    if (!r->entries || !r->jobs || (r->diff.count && !r->added)) return false;
    size_t i = 0, j = 0;
    while (i < idx->count || j < r->diff.count) {
        source_index_entry *old = i < idx->count ? idx->entries + i : NULL;
        source_change *c = j < r->diff.count ? r->diff.items + j : NULL;
        int cmp = !old ? 1 : !c ? -1 : strcmp(old->path, c->after.path);
        if (cmp <= 0) i++;
        else old = NULL;
        if (cmp >= 0) j++;
        else c = NULL;
        const source_index_entry *to = cached ? old : NULL;
        if (c) {
            if (cached && (old ? !same(old, &c->before) : c->kind != SOURCE_ADD)) return false;
            to = c->kind == SOURCE_DELETE ? NULL : &c->after;
            if (to && !supported(to)) return false;
        }
        const char *path = old ? old->path : c->after.path;
        bool take = selected(r, path);
        if (!take || same(old, to)) to = old;
        else if (source_str_eq_ci(source_edit_leaf(path), ".gitattributes")) return false;
        source_index_entry *out = NULL;
        if (to) {
            if (!old) r->added[r->nadded++] = path;
            out = &r->entries[r->count++];
            *out = *to;
            if (out != r->entries && strcmp(out[-1].path, path) >= 0) return false;
            smudge_racy(out, &idx->index_mtime);
        }
        if ((take && r->worktree) || (!r->restore && !r->worktree && !r->quiet && !r->json && out))
            r->jobs[r->njobs++] = (checkout){.path = path, .target = out};
    }
    if (r->restore) {
        for (size_t k = 0; k < r->npaths; k++) if (!r->paths[k].matched) return false;
    }
    return !r->nadded || source_paths_disjoint(idx, r->added, r->nadded, NULL);
}

typedef struct {
    int fd;
    const char *path;
    size_t prefix;
} directory;

static void close_dir(directory *d, int root) {
    if (d->fd >= 0 && d->fd != root) close(d->fd);
    d->fd = -1;
}

static int parent(directory *d, int root, const char *path, bool create, const char **leaf) {
    const char *last = strrchr(path, '/');
    *leaf = last ? last + 1 : path;
    size_t prefix = (size_t)(*leaf - path);
    if (d->fd >= 0 && d->prefix == prefix && (!prefix || !memcmp(path, d->path, prefix))) return d->fd;
    close_dir(d, root);
    int fd = root;
    for (const char *p = path; p < *leaf;) {
        const char *end = strchr(p, '/');
        char part[256];
        size_t n = (size_t)(end - p);
        int child = -1;
        if (n < sizeof(part)) {
            memcpy(part, p, n);
            part[n] = 0;
            int flags = O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC;
            child = openat(fd, part, flags);
            if (child < 0 && create && errno == ENOENT && (!mkdirat(fd, part, 0777) || errno == EEXIST))
                child = openat(fd, part, flags);
        } else errno = ENAMETOOLONG;
        if (fd != root) close(fd);
        if (child < 0) return errno == ENOENT ? -1 : -2;
        if (source_edit_attr_file(child, ".gitattributes") & SOURCE_ATTR_RULE_CHECKOUT) {
            close(child);
            return -2;
        }
        fd = child;
        p = end + 1;
    }
    *d = (directory){fd, path, prefix};
    return fd;
}

static bool matches(reset *r, int fd, const char *leaf, source_index_entry *e, const struct stat *st) {
    source_oid oid;
    if (S_ISLNK(e->mode)) {
        char buf[SOURCE_PATH_MAX];
        ssize_t n = readlinkat(fd, leaf, buf, sizeof(buf));
        if (n <= 0 || (size_t)n == sizeof(buf) ||
            source_hash_git_object(r->config.hash_alg, "blob", buf, (size_t)n, true, &oid)) return false;
    } else if (!S_ISREG(st->st_mode) || (r->config.file_mode && ((st->st_mode ^ e->mode) & 0100)) ||
               (e->file_size && e->file_size != (uint64_t)st->st_size) ||
               source_hash_blob_at(fd, leaf, r->config.hash_alg, (uint64_t)st->st_size, true, &oid)) return false;
    if (!source_oid_eq(&oid, &e->oid)) return false;
    source_index_entry_set_stat(e, st);
    return true;
}

static void temp_name(char *name, const checkout *job) {
    snprintf(name, 64, "src-reset-%ld-%p", (long)getpid(), (const void *)job);
}

static bool extract(reset *r, checkout *job) {
    const source_index_entry *e = job->target;
    source_obj_type type;
    uint8_t *data;
    size_t size;
    if (source_odb_read(&r->odb, &e->oid, &type, &data, &size)) return false;
    source_oid oid;
    bool ok = type == SOURCE_OBJ_BLOB && !source_hash_git_object(r->config.hash_alg, "blob", data, size, true, &oid) &&
              source_oid_eq(&oid, &e->oid);
    char name[64];
    temp_name(name, job);
    if (ok && S_ISLNK(e->mode)) {
        char *link = size && !memchr(data, 0, size) ? source_strdup_n((char *)data, size) : NULL;
        ok = link && !symlinkat(link, r->git, name);
        free(link);
        job->staged = ok;
    } else if (ok) {
        int fd = openat(r->git, name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, e->mode & 0100 ? 0777 : 0666);
        job->staged = ok = fd >= 0;
        if (ok) {
            ok = !source_write_all(fd, data, size);
            if (close(fd)) ok = false;
        }
    }
    free(data);
    return ok;
}

static bool inspect(reset *r, source_edit_dirs *dirs, directory *d, checkout *job) {
    struct stat st;
    if (job->target && source_index_entry_is_certifiable(job->target, &r->index.index_mtime) &&
        !source_edit_lstat(dirs, job->target, &st) &&
        source_index_entry_matches_stat(job->target, &st, true, r->config.file_mode)) return true;
    const char *leaf;
    int fd = parent(d, r->root, job->path, false, &leaf);
    if (fd == -2) return false;
    if (fd < 0 || fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW)) {
        if (fd >= 0 && errno != ENOENT) return false;
        if (!job->target) return true;
        job->dirty = 'D';
    } else {
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return false;
        if (job->target && matches(r, fd, leaf, job->target, &st)) return true;
        job->dirty = job->target && ((job->target->mode ^ st.st_mode) & S_IFMT) ? 'T' : 'M';
    }
    if (r->worktree && source_str_eq_ci(leaf, ".gitattributes")) return false;
    return !r->worktree || !job->target || extract(r, job);
}

static void *worker(void *arg) {
    reset *r = arg;
    directory dir = {.fd = -1};
    source_edit_dirs dirs;
    source_edit_dirs_init(&dirs, r->repo.top_level);
    while (!r->failed) {
        size_t start = atomic_fetch_add_explicit(&r->next, SOURCE_SCAN_CHUNK, memory_order_relaxed);
        if (start >= r->njobs) break;
        for (size_t j = start; j < start + SOURCE_SCAN_CHUNK && j < r->njobs; j++) {
            if (!inspect(r, &dirs, &dir, &r->jobs[j])) {
                r->failed = true;
                break;
            }
        }
    }
    close_dir(&dir, r->root);
    return NULL;
}

static bool prepare(reset *r) {
    pthread_t threads[7];
    size_t n = 0;
    size_t limit = r->njobs <= SOURCE_SCAN_CHUNK ? 1 : (size_t)source_cpu_count();
    while (n + 1 < limit && (n + 1) * SOURCE_SCAN_CHUNK < r->njobs && n < 7 &&
           !pthread_create(&threads[n], NULL, worker, r)) n++;
    worker(r);
    while (n) pthread_join(threads[--n], NULL);
    return !r->failed;
}

static void prune(int root, const char *path) {
    char buf[SOURCE_PATH_MAX];
    source_copy_cstr(buf, sizeof(buf), path);
    char *slash;
    while ((slash = strrchr(buf, '/'))) {
        *slash = 0;
        directory d = {.fd = -1};
        const char *leaf;
        int fd = parent(&d, root, buf, false, &leaf);
        bool removed = fd >= 0 && !unlinkat(fd, leaf, AT_REMOVEDIR);
        close_dir(&d, root);
        if (!removed) break;
    }
}

static bool install(reset *r) {
    directory dir = {.fd = -1};
    bool ok = true;
    for (size_t i = 0; ok && i < r->njobs; i++) {
        checkout *job = &r->jobs[i];
        if (!job->dirty) continue;
        const char *leaf;
        int fd = parent(&dir, r->root, job->path, job->staged, &leaf);
        if (fd < 0) ok = false;
        else if (!job->target) {
            ok = !unlinkat(fd, leaf, 0);
            close_dir(&dir, r->root);
            if (ok) prune(r->root, job->path);
        } else {
            char name[64];
            temp_name(name, job);
            ok = !renameat(r->git, name, fd, leaf);
            if (ok) {
                job->staged = false;
                struct stat st;
                ok = !fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW);
                if (ok) source_index_entry_set_stat(job->target, &st);
            }
        }
    }
    close_dir(&dir, r->root);
    return ok;
}

typedef struct {
    source_ref_lock head, branch, orig;
    source_buf line;
    int logs[2];
} refs;

static bool open_log(int *fd, const char *dir, const char *name, bool create) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof(path), "logs", name)) return false;
    int root = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0) return false;
    directory d = {.fd = -1};
    const char *leaf;
    int p = parent(&d, root, path, create, &leaf);
    if (p >= 0) *fd = openat(p, leaf, O_WRONLY | O_APPEND | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0), 0666);
    bool missing = p == -1 || (p >= 0 && *fd < 0 && errno == ENOENT);
    close_dir(&d, root);
    close(root);
    if (*fd < 0) return !create && missing;
    struct stat st;
    return !fstat(*fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1;
}

static bool direct_ref(const char *dir, const char *name) {
    struct stat st;
    if (!source_joined_stat(dir, name, &st, false)) return errno == ENOENT;
    if (!S_ISREG(st.st_mode)) return false;
    char *value = source_read_ref_alloc(dir, name);
    bool direct = value && strncmp(value, "ref:", 4);
    free(value);
    return direct;
}

static bool lock_refs(reset *r, refs *tx, const char *sym, const char *ident) {
    const source_repo *repo = &r->repo;
    if (!direct_ref(repo->git_dir, "ORIG_HEAD") || (*sym && (source_refs_has_df_conflict(repo->common_dir, sym) ||
        !direct_ref(repo->common_dir, sym)))) return false;
    char old[SOURCE_OID_MAX_HEXSZ + 1], next[SOURCE_OID_MAX_HEXSZ + 1], current[SOURCE_PATH_MAX];
    source_oid_to_hex(&r->head, old);
    source_oid_to_hex(&r->commit, next);
    bool change = !source_oid_eq(&r->commit, &r->head);
    if (source_buf_appendf(&tx->line, "%s %s %s\treset: moving to %s\n", old, next, ident, r->source)) return false;
    size_t n = 2u * r->head.len;
    old[n] = next[n] = '\n';
    source_oid check;
    if (source_refs_stage(&tx->head, repo->git_dir, "HEAD", next, n + 1) ||
        (*sym && source_refs_stage(&tx->branch, repo->common_dir, sym, next, n + 1)) ||
        source_refs_stage(&tx->orig, repo->git_dir, "ORIG_HEAD", old, n + 1) ||
        source_refs_read_head(repo->git_dir, repo->common_dir, r->config.hash_alg, &check, current, sizeof(current)) ||
        strcmp(current, sym) || !source_oid_eq(&check, &r->head)) return false;
    bool create = !r->extra.log_all_ref_updates_explicit || r->extra.log_all_ref_updates;
    return ((!*sym && !change) || open_log(&tx->logs[0], repo->git_dir, "HEAD", create)) &&
        (!*sym || !change || open_log(&tx->logs[1], repo->common_dir, sym, create));
}

static bool finish_refs(refs *tx, bool publish) {
    bool ok = publish;
    for (size_t i = 0; i < 2; i++) {
        if (tx->logs[i] < 0) continue;
        if (ok && source_write_all(tx->logs[i], tx->line.data, tx->line.len)) ok = false;
        close(tx->logs[i]);
    }
    source_buf_free(&tx->line);
    if (tx->orig.path && source_refs_finish(&tx->orig, ok)) ok = false;
    bool branch = tx->branch.path != NULL;
    if (branch && source_refs_finish(&tx->branch, ok)) ok = false;
    if (tx->head.path && source_refs_finish(&tx->head, ok && !branch)) ok = false;
    return ok;
}

static void report(reset *r) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    if (r->move) source_oid_to_hex(&r->commit, hex);
    if (r->json) {
        const char *mode = r->restore ? "restore" : !r->move ? "paths" :
                           r->worktree ? "hard" : r->staged ? "mixed" : "soft";
        printf("{\"mode\":\"%s\",\"staged\":%s,\"worktree\":%s", mode, r->staged ? "true" : "false",
               r->worktree ? "true" : "false");
        if (r->move) printf(",\"head\":\"%s\"", hex);
        puts("}");
    } else if (!r->quiet && !r->restore && r->worktree) {
        uint8_t *data;
        size_t len;
        printf("HEAD is now at %.7s", hex);
        if (!source_odb_read_commit(&r->odb, &r->commit, &data, &len)) {
            for (size_t i = 1; i < len; i++) {
                if (data[i - 1] != '\n' || data[i] != '\n') continue;
                size_t start = i + 1;
                while (start < len && data[start] == '\n') start++;
                size_t end = start;
                while (end < len && data[end] != '\n') end++;
                if (end > start) {
                    putchar(' ');
                    fwrite(data + start, 1, end - start, stdout);
                }
                break;
            }
            free(data);
        }
        putchar('\n');
    } else if (!r->quiet && !r->restore) {
        bool first = true;
        for (size_t i = 0; i < r->njobs; i++) {
            if (!r->jobs[i].dirty) continue;
            if (first) puts("Unstaged changes after reset:");
            first = false;
            printf("%c\t%s\n", r->jobs[i].dirty, r->jobs[i].path);
        }
    }
}

static int execute(reset *r, const char *ident) {
    const source_repo *repo = &r->repo;
    int rc = -1;
    bool write_index = r->staged || !r->source;
    bool publish = r->staged;
    int fd = -1;
    char sym[SOURCE_PATH_MAX], index[SOURCE_PATH_MAX], lock[SOURCE_PATH_MAX];
    refs tx = {.logs = {-1, -1}};
    if (source_path_join(index, sizeof(index), repo->git_dir, "index") ||
        source_path_join(lock, sizeof(lock), repo->git_dir, "index.lock")) return -1;
    if (write_index) {
        fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
        if (fd < 0) return source_error(r->json, "Cannot lock the index.", 128);
    }
    if (!read_index(r, index) ||
        (r->move && (source_refs_read_head(repo->git_dir, repo->common_dir, r->config.hash_alg, &r->head, sym, sizeof(sym)) ||
         (*sym && (strncmp(sym, "refs/heads/", 11) || !source_refs_is_valid_branch_name(sym + 11))))) ||
        !resolve(r)) goto done;
    bool refresh = refresh_only(r);
    if ((r->staged || r->worktree) && (!plan(r, refresh) || !prepare(r))) goto done;
    if (r->move && !lock_refs(r, &tx, sym, ident)) {
        rc = source_error(r->json, "Cannot lock the reset references or open their logs.", 128);
        goto done;
    }
    rc = 1;
    if (r->worktree && !install(r)) goto done;
    if (refresh) {
        if (source_index_refresh_locked(fd, r->config.hash_alg, &r->index, &publish)) goto done;
    } else if (r->staged) {
        source_index next = {.version = r->index.version, .entries = r->entries, .count = r->count};
        if (source_index_write_locked(fd, r->config.hash_alg, &next, r->move)) goto done;
    }
    rc = 0;
done:
    if (write_index) {
        if (close(fd) && !rc) rc = 1;
        if (source_finish_lock(lock, index, !rc && publish)) rc = 1;
    }
    if (!finish_refs(&tx, !rc) && !rc) rc = 1;
    if (!rc) report(r);
    if (rc == 1) return source_error(r->json, r->restore ? "Restore failed." : "Reset failed.", 1);
    return rc;
}

int source_edit_reset(int argc, char **argv) {
    reset r = {.root = -1, .git = -1};
    int rc = -1;
    source_buf ident = {0};
    if (parse(&r, argc, argv) && eligible(&r) &&
        (!r.move || (!r.extra.needs_git_ident && source_reflog_ident(&r.extra, &ident))) &&
        !source_odb_open(&r.odb, r.repo.common_dir, r.config.hash_alg)) {
        r.root = open(r.repo.top_level, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        r.git = open(r.repo.git_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (r.root >= 0 && r.git >= 0 && !(source_edit_attr_file(r.root, ".gitattributes") & SOURCE_ATTR_RULE_CHECKOUT))
            rc = execute(&r, ident.data);
        for (size_t i = 0; i < r.njobs; i++) {
            if (!r.jobs[i].staged) continue;
            char name[64];
            temp_name(name, &r.jobs[i]);
            unlinkat(r.git, name, 0);
        }
        if (r.root >= 0) close(r.root);
        if (r.git >= 0) close(r.git);
        source_odb_close(&r.odb);
    }
    source_buf_free(&ident);
    source_index_free(&r.index);
    source_diff_free(&r.diff);
    free(r.paths);
    free(r.jobs);
    free(r.entries);
    free(r.added);
    return rc;
}
