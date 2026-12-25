#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "config.h"
#include "cow.h"
#include "hash.h"
#include "refs.h"
#include "worktree.h"

#include <errno.h>
#include <signal.h>
#include <stdalign.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>

static volatile sig_atomic_t cancelled;

static void cancel_switch(int sig) {
    cancelled = sig;
}

typedef struct directory directory;
struct directory {
    directory *parent, *previous;
    const char *path, *name;
    size_t len;
    int fd;
    bool created, prune;
};

typedef struct {
    const source_repo *repo;
    const char *ref;
    char cwd[SOURCE_PATH_MAX];
    char index[SOURCE_PATH_MAX];
    char lock[SOURCE_PATH_MAX];
    char head_lock[SOURCE_PATH_MAX];
    int index_fd;
    source_config_extra extra;
    source_oid head, target;
    directory *dirs;
    bool ignore_case;
} switch_state;

static int path_byte(unsigned char c) {
    if (!c) return 0;
    if (c == '/') return 1;
    return (c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c) + 1;
}

static int path_order(const void *a, const void *b, bool overlap) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    for (;;) {
        int l = path_byte((unsigned char)*x++), r = path_byte((unsigned char)*y++);
        if (overlap && l <= 1 && r <= 1 && (!l || !r)) return 0;
        if (l != r || !l) return l - r;
    }
}

static int compare_paths(const void *a, const void *b) {
    return path_order(a, b, false);
}

static int compare_targets(const void *a, const void *b) {
    return path_order(a, b, true);
}

static bool distinct_targets(const source_diff *diff, const source_index *idx) {
    if (!diff->count) return true;
    const char **paths = calloc(diff->count, sizeof(*paths));
    if (!paths) return false;
    size_t n = 0, end = diff->count;
    for (size_t i = 0; i < diff->count; i++) {
        const source_change *c = &diff->items[i];
        paths[c->kind == SOURCE_DELETE ? --end : n++] = c->after.path;
    }
    size_t deleted = diff->count - n;
    qsort(paths, n, sizeof(*paths), compare_paths);
    qsort(paths + n, deleted, sizeof(*paths), compare_paths);
    bool ok = true;
    for (size_t i = 1; ok && i < n; i++)
        ok = compare_targets(paths + i - 1, paths + i) != 0;
    for (size_t i = 0, j = 0; ok && i < idx->count; i++) {
        const char *path = idx->entries[i].path;
        while (j < diff->count && strcmp(diff->items[j].after.path, path) < 0) j++;
        if (j < diff->count && !strcmp(diff->items[j].after.path, path)) continue;
        ok = !bsearch(&path, paths, n, sizeof(*paths), compare_targets) &&
             !bsearch(&path, paths + n, deleted, sizeof(*paths), compare_targets);
    }
    free(paths);
    return ok;
}

typedef struct {
    char temp[64];
    const char *leaf;
    int fd, status;
    struct stat expected;
} replacement;

static bool matches(int parent, const char *path, const source_index_entry *entry, source_hash_alg alg,
                    struct stat *st, const source_index *idx) {
    source_oid oid;
    if (fstatat(parent, path, st, AT_SYMLINK_NOFOLLOW)) return false;
    if (S_ISLNK(entry->mode)) {
        char target[SOURCE_PATH_MAX];
        ssize_t n = readlinkat(parent, path, target, sizeof(target));
        return n > 0 && (size_t)n < sizeof(target) &&
               !source_hash_git_object(alg, "blob", target, (size_t)n, true, &oid) && source_oid_eq(&oid, &entry->oid);
    }
    if (!S_ISREG(st->st_mode) || ((st->st_mode ^ entry->mode) & 0100)) return false;
    if (idx && source_index_entry_is_certifiable(entry, &idx->index_mtime) &&
        source_index_entry_matches_stat(entry, st, true, true)) return true;
    int fd = openat(parent, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    int rc = source_hash_file_as_blob(alg, fd, (uint64_t)st->st_size, true, &oid);
    close(fd);
    return !rc && source_oid_eq(&oid, &entry->oid);
}

static bool indexable(const source_index_entry *e) {
    return (e->mode == 0100644 || e->mode == 0100755 || e->mode == 0120000) &&
           !(e->ext_flags & SOURCE_CE_EXT_SKIP_WORKTREE);
}

static bool supported(const source_index_entry *e) {
    const char *leaf = strrchr(e->path, '/');
    leaf = leaf ? leaf + 1 : e->path;
    return indexable(e) && !source_str_eq_ci(leaf, ".gitattributes") && !source_str_eq_ci(leaf, ".gitmodules");
}

static bool attributes_safe(const char *path, const source_index *idx) {
    const source_index_entry *tracked = NULL;
    if (idx) {
        size_t pos = source_index_lower_bound(idx, path, strlen(path));
        if (pos < idx->count && !strcmp(idx->entries[pos].path, path)) tracked = &idx->entries[pos];
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT && !tracked;
    struct stat st;
    char data[16385];
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size < sizeof(data) &&
              read(fd, data, sizeof(data)) == st.st_size;
    close(fd);
    if (!ok || memchr(data, 0, (size_t)st.st_size)) return false;
    if (tracked) {
        source_hash_alg alg = tracked->oid.len == SOURCE_OID_SHA1_RAWSZ ? SOURCE_HASH_SHA1 : SOURCE_HASH_SHA256;
        source_oid oid;
        if (!S_ISREG(tracked->mode) || source_hash_git_object(alg, "blob", data, (size_t)st.st_size, true, &oid) ||
            !source_oid_eq(&oid, &tracked->oid)) return false;
    }
    data[st.st_size] = 0;
    static const char *const attrs[] = {"working-tree-encoding", "filter", "eol", "text", "crlf", "ident"};
    const char *ws = " \t\r\n\v\f";
    char *save;
    for (char *p = strtok_r(data, ws, &save); p; p = strtok_r(NULL, ws, &save)) {
        if (*p == '-' || *p == '!') p++;
        p[strcspn(p, "=")] = 0;
        if (source_str_index(p, attrs, sizeof(attrs) / sizeof(*attrs), true) >= 0) return false;
    }
    return true;
}

static int open_parent(switch_state *state, const source_index *idx, source_diff *diff,
                       const source_change *change, replacement *file) {
    const char *path = change->after.path;
    if (!source_path_is_safe(path, strlen(path))) return SOURCE_ERR_FALLBACK;
    directory *dir = state->dirs;
    while (dir && (strncmp(path, dir->path, dir->len) || path[dir->len] != '/')) dir = dir->parent;
    file->fd = dir ? dir->fd : AT_FDCWD;
    file->leaf = path + (dir ? dir->len + 1 : 0);
    for (const char *p = file->leaf; *p; p++) {
#ifdef __APPLE__
        if ((unsigned char)*p >= 128) return SOURCE_ERR_FALLBACK;
#endif
        if (*p != '/') continue;
        size_t len = (size_t)(p - path);
        size_t pos = source_index_lower_bound(idx, path, len);
        if (pos < idx->count && idx->entries[pos].path_len == len &&
            !memcmp(path, idx->entries[pos].path, len)) return SOURCE_ERR_FALLBACK;
        directory *next = source_arena_alloc(&diff->paths, sizeof(*next), alignof(directory));
        char *name = source_arena_strndup(&diff->paths, file->leaf, (size_t)(p - file->leaf));
        if (!next || !name) return SOURCE_ERR_NOMEM;
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int fd = openat(file->fd, name, flags);
        bool created = false;
        if (fd < 0 && errno == ENOENT && !mkdirat(file->fd, name, 0777)) {
            created = true;
            fd = openat(file->fd, name, flags);
        }
        if (fd < 0) {
            struct stat st;
            if (created) unlinkat(file->fd, name, AT_REMOVEDIR);
            if (!fstatat(file->fd, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode)) {
                fprintf(stderr, "refusing to switch through symlink: %.*s\n", (int)len, path);
                return SOURCE_ERR_EXISTS;
            }
            return SOURCE_ERR_FALLBACK;
        }
        *next = (directory){dir, state->dirs, path, name, len, fd, created, false};
        state->dirs = dir = next;
        file->fd = fd;
        file->leaf = p + 1;
        char attrs[SOURCE_PATH_MAX];
        if (snprintf(attrs, sizeof(attrs), "%.*s/.gitattributes", (int)len, path) >= SOURCE_PATH_MAX ||
            !attributes_safe(attrs, idx)) return SOURCE_ERR_FALLBACK;
    }
    if (dir && change->kind == SOURCE_DELETE) dir->prune = true;
    return SOURCE_OK;
}

static int prepare(const source_index *idx, source_hash_alg alg, source_change *c, replacement *file) {
    const char *path = c->after.path;
    if (!supported(c->kind == SOURCE_DELETE ? &c->before : &c->after)) return SOURCE_ERR_FALLBACK;
    size_t i = source_index_lower_bound(idx, path, c->after.path_len);
    c->index_pos = i;
    const source_index_entry *e = i < idx->count ? &idx->entries[i] : NULL;
    if (c->kind == SOURCE_ADD) {
        struct stat st;
        if ((e && !strcmp(e->path, path)) || !fstatat(file->fd, file->leaf, &st, AT_SYMLINK_NOFOLLOW) ||
            errno != ENOENT) return SOURCE_ERR_FALLBACK;
        char prefix[SOURCE_PATH_MAX];
        size_t len = c->after.path_len;
        memcpy(prefix, path, len);
        prefix[len++] = '/';
        size_t lo = source_index_lower_bound(idx, prefix, len);
        if (lo < idx->count && !strncmp(idx->entries[lo].path, prefix, len)) return SOURCE_ERR_FALLBACK;
        return SOURCE_OK;
    }
    if (!e || strcmp(e->path, path) || e->mode != c->before.mode ||
        !source_oid_eq(&e->oid, &c->before.oid) || (e->flags & SOURCE_CE_VALID) ||
        e->ext_flags) return SOURCE_ERR_FALLBACK;
    if (!matches(file->fd, file->leaf, e, alg, &file->expected, idx)) {
        fprintf(stderr, "local changes would be overwritten by switch: %s\n", path);
        return SOURCE_ERR_EXISTS;
    }
    return SOURCE_OK;
}

static bool donor_safe(const char *path) {
    char buf[SOURCE_PATH_MAX];
    if (!source_path_is_safe(path, strlen(path))) return false;
    strcpy(buf, path);
    for (char *p = buf; *p; p++) {
#ifdef __APPLE__
        if ((unsigned char)*p >= 128) return false;
#endif
        if (*p != '/') continue;
        *p = 0;
        struct stat st;
        if (lstat(buf, &st) || !S_ISDIR(st.st_mode)) return false;
        *p = '/';
    }
    return true;
}

static bool stage_file(source_odb *odb, source_change *c, replacement *file) {
    source_index_entry *entry = &c->after;
    const char *temp = file->temp;
    struct stat st;
    if (c->donor && donor_safe(c->donor->path) &&
        !lstat(c->donor->path, &st) && S_ISREG(st.st_mode) && (st.st_mode & 07777) == (entry->mode & 0777) &&
        !source_cow_clone_file_simple(c->donor->path, temp, (mode_t)(entry->mode & 0777))) {
        if (matches(AT_FDCWD, temp, entry, odb->hash_alg, &st, NULL)) {
            source_index_entry_set_stat(entry, &st);
            return true;
        }
        unlink(temp);
    }
    source_target_entry target = {.mode = entry->mode, .oid = entry->oid};
    if (write_odb_entry_at(odb, AT_FDCWD, temp, &target, S_ISLNK(entry->mode)) ||
        !target.has_stat || (S_ISREG(entry->mode) && ((target.out_stat.st_mode ^ entry->mode) & 0100))) return false;
    source_index_entry_set_stat(entry, &target.out_stat);
    return true;
}

typedef struct {
    source_odb *odb;
    const source_diff *diff;
    replacement *files;
    const source_index *index;
    _Atomic size_t next;
} stage_work;

static void *stage_batch(void *arg) {
    stage_work *work = arg;
    for (;;) {
        size_t i = work->next++;
        if (i >= work->diff->count) return NULL;
        source_change *c = &work->diff->items[i];
        replacement *file = &work->files[i];
        if (work->index) file->status = prepare(work->index, work->odb->hash_alg, c, file);
        else if (c->kind != SOURCE_DELETE && !stage_file(work->odb, c, file)) return work;
    }
}

static bool stage_files(source_odb *odb, const source_diff *diff, replacement *files, const source_index *index) {
    stage_work work = {.odb = odb, .diff = diff, .files = files, .index = index};
    pthread_t workers[3];
    size_t n = 0;
    while (n < 3 && diff->count >= 16 * (n + 1) &&
           !pthread_create(&workers[n], NULL, stage_batch, &work)) n++;
    bool ok = !stage_batch(&work);
    while (n) {
        void *failed;
        if (pthread_join(workers[--n], &failed) || failed) ok = false;
    }
    return ok;
}

static void close_parents(switch_state *state, bool committed) {
    for (directory *dir = state->dirs; dir; dir = dir->previous) {
        close(dir->fd);
        int parent = dir->parent ? dir->parent->fd : AT_FDCWD;
        if (!committed) {
            if (dir->created) unlinkat(parent, dir->name, AT_REMOVEDIR);
        } else if (dir->prune) {
            char path[SOURCE_PATH_MAX], real[SOURCE_PATH_MAX];
            memcpy(path, dir->path, dir->len);
            path[dir->len] = 0;
            if (!source_path_realpath(path, real, sizeof(real)) && !source_path_is_within(real, state->cwd) &&
                !unlinkat(parent, dir->name, AT_REMOVEDIR) && dir->parent) dir->parent->prune = true;
        }
    }
}

static int move_file(int from_fd, const char *from, int to_fd, const char *to, bool exchange) {
#ifdef __APPLE__
    return renameatx_np(from_fd, from, to_fd, to, exchange ? RENAME_SWAP : RENAME_EXCL);
#else
    return renameat2(from_fd, from, to_fd, to, exchange ? RENAME_EXCHANGE : RENAME_NOREPLACE);
#endif
}

static bool unchanged(int fd, const char *path, const struct stat *expected, bool moved) {
    struct stat st;
    if (fstatat(fd, path, &st, AT_SYMLINK_NOFOLLOW) ||
        st.st_dev != expected->st_dev || st.st_ino != expected->st_ino ||
        st.st_size != expected->st_size || st.st_mode != expected->st_mode ||
        st.st_mtime != expected->st_mtime || (!moved && st.st_ctime != expected->st_ctime)) return false;
#ifdef __APPLE__
    return st.st_mtimespec.tv_nsec == expected->st_mtimespec.tv_nsec &&
           (moved || st.st_ctimespec.tv_nsec == expected->st_ctimespec.tv_nsec);
#else
    return st.st_mtim.tv_nsec == expected->st_mtim.tv_nsec &&
           (moved || st.st_ctim.tv_nsec == expected->st_ctim.tv_nsec);
#endif
}

static int install(const source_change *c, const replacement *file, bool undo) {
    if (c->kind == (undo ? SOURCE_ADD : SOURCE_DELETE))
        return move_file(file->fd, file->leaf, AT_FDCWD, file->temp, false);
    return move_file(AT_FDCWD, file->temp, file->fd, file->leaf,
                     c->kind != SOURCE_ADD && c->kind != SOURCE_DELETE);
}

static bool rollback_file(const source_change *c, const replacement *file, source_hash_alg alg) {
    if (c->kind != SOURCE_DELETE && !unchanged(file->fd, file->leaf, &file->expected, false)) {
        fprintf(stderr, "preserving concurrent change to %s\n", c->after.path);
        struct stat st;
        return c->kind == SOURCE_ADD || matches(AT_FDCWD, file->temp, &c->before, alg, &st, NULL);
    }
    if (install(c, file, true)) return false;
    return c->kind == SOURCE_DELETE || unchanged(AT_FDCWD, file->temp, &file->expected, true);
}

static int rebuild_index(const switch_state *state, const source_index *idx,
                         const source_diff *diff, source_hash_alg alg) {
    source_index_entry *entries = calloc(idx->count + diff->count, sizeof(*entries));
    if (!entries) return SOURCE_ERR_NOMEM;
    size_t i = 0, count = 0;
    for (size_t j = 0; j <= diff->count; j++) {
        const source_change *c = j < diff->count ? &diff->items[j] : NULL;
        size_t end = c ? c->index_pos : idx->count;
        while (i < end) {
            source_index_entry *e = &entries[count++];
            *e = idx->entries[i++];
            if (e->mtime_sec >= idx->index_mtime.tv_sec) e->file_size = 0;
        }
        if (!c) break;
        if (c->kind != SOURCE_ADD) i++;
        if (c->kind != SOURCE_DELETE) entries[count++] = c->after;
    }
    int rc = source_index_write(state->lock, (int)idx->version, alg, entries, count, false);
    free(entries);
    return rc;
}

static int update_index(const switch_state *state, const source_index *idx,
                        const source_diff *diff, source_hash_alg alg) {
    for (size_t j = 0; j < diff->count; j++) {
        source_change_kind kind = diff->items[j].kind;
        if (kind == SOURCE_ADD || kind == SOURCE_DELETE) return rebuild_index(state, idx, diff, alg);
    }
    size_t rawsz = source_oid_rawsz(alg);
    uint8_t *data = idx->mmap_base;
    if (mprotect(data, idx->mmap_len, PROT_READ | PROT_WRITE)) return SOURCE_ERR_IO;
    for (size_t i = 0; i < idx->count; i++) {
        const source_index_entry *e = &idx->entries[i];
        if (e->file_size && e->mtime_sec >= idx->index_mtime.tv_sec)
            source_put_be32(data + e->offset + offsetof(source_index_entry, file_size), 0);
    }
    for (size_t j = 0; j < diff->count; j++) {
        const source_change *c = &diff->items[j];
        uint8_t *dest = data + idx->entries[c->index_pos].offset;
        for (size_t k = 0; k < 40; k += 4) {
            uint32_t word;
            memcpy(&word, (const uint8_t *)&c->after + k, sizeof(word));
            source_put_be32(dest + k, word);
        }
        memcpy(dest + 40, c->after.oid.bytes, rawsz);
    }
    source_oid checksum;
    int rc = source_hash_buffer(alg, data, idx->entries_end, &checksum);
    if (!rc) {
        memcpy(data + idx->entries_end, checksum.bytes, rawsz);
        rc = source_write_all(state->index_fd, data, idx->entries_end + rawsz);
    }
    return rc;
}

static bool committer_ident(const source_config_extra *cfg, source_buf *ident) {
    const char *name = getenv("GIT_COMMITTER_NAME");
    const char *email = getenv("GIT_COMMITTER_EMAIL");
    if (!name) name = cfg->user_name;
    if (!email) email = cfg->user_email[0] ? cfg->user_email : getenv("EMAIL");
    time_t now;
    struct tm local;
    if (!cfg->needs_git_ident && !getenv("GIT_COMMITTER_DATE") && *name && email && *email &&
        !strpbrk(name, "<>\r\n") && !strpbrk(email, "<>\r\n") &&
        (now = time(NULL)) != (time_t)-1 && localtime_r(&now, &local)) {
        long minutes = labs(local.tm_gmtoff) / 60;
        return !source_buf_appendf(ident, "%s <%s> %lld %c%02ld%02ld", name, email, (long long)now,
                                   local.tm_gmtoff < 0 ? '-' : '+', minutes / 60, minutes % 60);
    }
    const char *args[] = {"var", "GIT_COMMITTER_IDENT", NULL};
    return source_run_git_trimmed(NULL, args, false, ident);
}

typedef struct {
    const source_index *index;
    source_hash_alg alg;
    bool valid;
} index_check;

static void *verify_index(void *arg) {
    index_check *check = arg;
    const source_index *idx = check->index;
    size_t body = idx->mmap_len - source_oid_rawsz(check->alg);
    source_oid checksum;
    check->valid = !source_hash_buffer(check->alg, idx->mmap_base, body, &checksum) &&
                   !memcmp(checksum.bytes, idx->mmap_base + body, checksum.len);
    return NULL;
}

static int preflight(switch_state *state, source_odb *odb, const source_oid *from, const source_oid *to,
                     const source_index *idx, source_diff *diff, replacement **out) {
    if (idx->has_split_or_sparse || idx->has_unmerged) return SOURCE_ERR_FALLBACK;
    index_check check = {.index = idx, .alg = odb->hash_alg};
    pthread_t verifier;
    bool parallel = idx->mmap_len >= 262144 && !pthread_create(&verifier, NULL, verify_index, &check);
    if (!parallel) verify_index(&check);
    int rc = SOURCE_ERR_FALLBACK;
    if (source_tree_diff(odb, from, to, idx, diff)) goto done;
    for (size_t i = 0; i < idx->count; i++) {
        const source_index_entry *e = &idx->entries[i];
        if (!indexable(e) || (i && strcmp(idx->entries[i - 1].path, e->path) >= 0)) goto done;
    }
    if (state->ignore_case && !distinct_targets(diff, idx)) {
        fprintf(stderr, "case-insensitive path conflict during switch\n");
        rc = SOURCE_ERR_EXISTS;
        goto done;
    }
    if (!attributes_safe(".gitattributes", idx)) goto done;
    replacement *files = calloc(diff->count + 1, sizeof(*files));
    if (!files) goto done;
    *out = files;
    source_bump_nofile();
    for (size_t i = 0; i < diff->count; i++) {
        const char *path = diff->items[i].after.path;
        if (i && strcmp(diff->items[i - 1].after.path, path) >= 0) goto done;
        int err = open_parent(state, idx, diff, &diff->items[i], &files[i]);
        if (err) {
            rc = err;
            goto done;
        }
    }
    if (!stage_files(odb, diff, files, idx)) goto done;
    rc = SOURCE_OK;
    for (size_t i = 0; i < diff->count; i++) {
        if (files[i].status) rc = files[i].status;
        if (rc == SOURCE_ERR_EXISTS) break;
    }
done:
    if (parallel) pthread_join(verifier, NULL);
    return check.valid ? rc : SOURCE_ERR_FORMAT;
}

static int check_branch(const switch_state *state) {
    int rc = source_refs_check_worktrees(state->repo->common_dir, state->ref, !state->extra.common_bare, NULL, NULL, NULL);
    if (rc == SOURCE_ERR_EXISTS) {
        fprintf(stderr, "fatal: '%s' is already checked out in another worktree\n", state->ref + 11);
        return 128;
    }
    if (rc) {
        fprintf(stderr, "cannot verify branch ownership\n");
        return 1;
    }
    return SOURCE_OK;
}

static int checkout(source_odb *odb, const source_index *idx, const source_diff *diff,
                    switch_state *state, const char *message, replacement *files) {
    int rc = SOURCE_ERR_FALLBACK;
    const source_repo *repo = state->repo;
    char head[SOURCE_PATH_MAX], log[SOURCE_PATH_MAX];
    char target_lock[SOURCE_PATH_MAX];
    int log_fd = -1, guard = -1;
    bool locked_target = false;
    source_buf ident = {0};
    source_buf line = {0};
    size_t installed = 0;
    char stage[] = ".source-XXXXXX";
    bool staged = false;
    if (source_path_join(head, sizeof(head), repo->git_dir, "HEAD") ||
        source_path_join(log, sizeof(log), repo->git_dir, "logs/HEAD") ||
        snprintf(target_lock, sizeof(target_lock), "%s/%s.lock", repo->common_dir, state->ref) >= SOURCE_PATH_MAX)
        goto done;
    log_fd = open(log, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (log_fd < 0 && errno != ENOENT) goto done;
    if (log_fd >= 0) {
        char old[65], target[65];
        struct stat st;
        source_oid_to_hex(&state->head, old);
        source_oid_to_hex(&state->target, target);
        if (fstat(log_fd, &st) || !S_ISREG(st.st_mode) ||
            !committer_ident(&state->extra, &ident) ||
            source_buf_appendf(&line, "%s %s %s\t%s\n", old, target, ident.data, message)) goto done;
    }
    int fd = open(target_lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) {
        if (errno == EEXIST) {
            perror(target_lock);
            rc = 1;
        }
        goto done;
    }
    locked_target = true;
    close(fd);
    source_oid current;
    if (source_read_symref_joined(repo->common_dir, state->ref, NULL, 0) ||
        source_refs_resolve_ref(repo->git_dir, repo->common_dir, odb->hash_alg, state->ref, &current) ||
        !source_oid_eq(&current, &state->target)) goto done;
    if (!mkdtemp(stage)) goto done;
    staged = true;
    for (size_t i = 0; i < diff->count; i++)
        snprintf(files[i].temp, sizeof(files[i].temp), "%s/%zu", stage, i);
    if (cancelled || !stage_files(odb, diff, files, NULL)) goto done;
    rc = 1;
    char registration[SOURCE_PATH_MAX];
    if (cancelled || source_path_join(registration, sizeof(registration), repo->common_dir, "source-worktree.lock"))
        goto done;
    guard = open(registration, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0666);
    struct stat lock_stat;
    if (guard < 0 || fstat(guard, &lock_stat) || !S_ISREG(lock_stat.st_mode) || lock_stat.st_nlink != 1 ||
        flock(guard, LOCK_EX)) {
        fprintf(stderr, "cannot lock worktree registration at %s\n", registration);
        goto done;
    }
    rc = check_branch(state);
    if (rc) goto done;
    rc = 1;
    while (installed < diff->count) {
        if (cancelled) goto done;
        replacement *file = &files[installed];
        source_change *c = &diff->items[installed];
        if ((c->kind != SOURCE_ADD && !unchanged(file->fd, file->leaf, &file->expected, false)) ||
            install(c, file, false)) {
            fprintf(stderr, "cannot install %s\n", c->after.path);
            goto done;
        }
        installed++;
        if (c->kind != SOURCE_DELETE) {
            struct stat st;
            if (fstatat(file->fd, file->leaf, &st, AT_SYMLINK_NOFOLLOW) ||
                !source_index_entry_matches_stat_ex(&c->after, &st, false, true, false)) {
                fprintf(stderr, "cannot verify installed file: %s\n", c->after.path);
                goto done;
            }
            file->expected = st;
            source_index_entry_set_stat(&c->after, &st);
        }
    }
    if (cancelled) goto done;
    if (update_index(state, idx, diff, odb->hash_alg)) {
        fprintf(stderr, "cannot write index\n");
        goto done;
    }
    int closed = close(state->index_fd);
    state->index_fd = -1;
    if (cancelled) goto done;
    if (closed || move_file(AT_FDCWD, state->lock, AT_FDCWD, state->index, true)) {
        perror(state->index);
        goto done;
    }
    if (cancelled || rename(state->head_lock, head)) {
        if (!cancelled) perror(head);
        if (move_file(AT_FDCWD, state->lock, AT_FDCWD, state->index, true)) {
            fprintf(stderr, "cannot restore index, original at %s\n", state->lock);
            state->lock[0] = 0;
        }
        goto done;
    }
    state->head_lock[0] = 0;
    rc = SOURCE_OK;
    if (log_fd >= 0 && source_write_all(log_fd, line.data, line.len)) perror(log);
done:
    if (guard >= 0) close(guard);
    if (staged) {
        for (size_t i = diff->count; i > 0;) {
            i--;
            const source_change *c = &diff->items[i];
            replacement *file = &files[i];
            if (rc && i < installed && !rollback_file(c, file, odb->hash_alg)) {
                fprintf(stderr, "cannot restore %s (staging path %s)\n", c->after.path, file->temp);
                continue;
            }
            if (c->kind != (rc ? SOURCE_DELETE : SOURCE_ADD)) unlink(file->temp);
        }
        if (rmdir(stage)) perror(stage);
    }
    if (locked_target) unlink(target_lock);
    if (log_fd >= 0) close(log_fd);
    source_buf_free(&line);
    source_buf_free(&ident);
    return rc;
}

static bool eligible(const source_repo *repo, source_config *cfg, switch_state *state) {
    char hook[SOURCE_PATH_MAX], attrs[SOURCE_PATH_MAX];
    source_config_extra *extra = &state->extra;
    if (source_config_load(repo->git_dir, repo->common_dir, repo->top_level, NULL, cfg, extra) ||
        extra->has_worktree || cfg->sparse_checkout || cfg->has_content_filter || cfg->has_config_hooks || cfg->hooks_path[0] ||
        cfg->has_reftable || cfg->has_promisor || cfg->has_fsmonitor || cfg->autocrlf || cfg->attributes_file[0] ||
        !cfg->symlinks || extra->has_invalid_config || extra->has_onbranch_include || extra->has_attr_tree ||
        (source_xdg_git_path("attributes", attrs, sizeof(attrs)) && !attributes_safe(attrs, NULL)) ||
        !attributes_safe("/etc/gitattributes", NULL) ||
        source_path_join(attrs, sizeof(attrs), repo->common_dir, "info/attributes") ||
        !attributes_safe(attrs, NULL)) return false;
    const char *hooks[] = {"hooks/post-checkout", "hooks/reference-transaction", "hooks/post-index-change"};
    for (size_t i = 0; i < sizeof(hooks) / sizeof(*hooks); i++)
        if (source_path_join(hook, sizeof(hook), repo->common_dir, hooks[i]) || !access(hook, X_OK)) return false;
    const char *states[] = {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-apply",
                            "rebase-merge", "sequencer", "BISECT_LOG"};
    for (size_t i = 0; i < sizeof(states) / sizeof(*states); i++)
        if (source_joined_stat(repo->git_dir, states[i], NULL, false)) return false;
    state->ignore_case = cfg->ignore_case;
#ifdef __APPLE__
    state->ignore_case = true;
#endif
    return true;
}

static int switch_locked(switch_state *state, source_odb *odb, const char *branch) {
    const source_repo *repo = state->repo;
    const char *ref = state->ref;
    source_oid from, to;
    char sym[SOURCE_PATH_MAX], hex[65], message[2 * SOURCE_PATH_MAX + 64];
    source_hash_alg alg = odb->hash_alg;
    if (source_refs_read_head(repo->git_dir, repo->common_dir, alg, &state->head, sym, sizeof(sym)) ||
        !strcmp(sym, ref) || source_read_symref_joined(repo->common_dir, ref, NULL, 0) ||
        source_refs_resolve_ref(repo->git_dir, repo->common_dir, alg, ref, &state->target) ||
        source_refs_commit_tree(odb, &state->head, &from, NULL, NULL) ||
        source_refs_commit_tree(odb, &state->target, &to, NULL, NULL)) return SOURCE_ERR_FALLBACK;
    int rc = check_branch(state);
    if (rc) return rc;
    source_oid_to_hex(&state->head, hex);
    snprintf(message, sizeof(message), "checkout: moving from %s to %s",
             !strncmp(sym, "refs/heads/", 11) ? sym + 11 : hex, branch);
    source_index idx;
    if (source_index_read(state->index, alg, &idx)) return SOURCE_ERR_FALLBACK;
    source_diff diff = {0};
    replacement *files = NULL;
    rc = preflight(state, odb, &from, &to, &idx, &diff, &files);
    if (cancelled) rc = 1;
    if (!rc) rc = checkout(odb, &idx, &diff, state, message, files);
    free(files);
    close_parents(state, !rc);
    source_diff_free(&diff);
    source_index_free(&idx);
    return rc;
}

static int native_switch(const char *branch) {
    source_repo repo;
    source_config cfg;
    char ref[SOURCE_PATH_MAX];
    switch_state state = {.repo = &repo, .ref = ref};
    if (source_repo_env() || getenv("GIT_INDEX_FILE") ||
        getenv("GIT_OBJECT_DIRECTORY") || getenv("GIT_ATTR_SOURCE") || !source_refs_is_valid_branch_name(branch) ||
        source_path_join(ref, sizeof(ref), "refs/heads", branch) ||
        source_repo_discover(NULL, &repo) || repo.is_bare || !eligible(&repo, &cfg, &state) ||
        !getcwd(state.cwd, sizeof(state.cwd)) ||
        source_path_join(state.head_lock, sizeof(state.head_lock), repo.git_dir, "HEAD.lock") ||
        source_path_join(state.index, sizeof(state.index), repo.git_dir, "index") ||
        source_path_join(state.lock, sizeof(state.lock), repo.git_dir, "index.lock") || chdir(repo.top_level))
        return SOURCE_ERR_FALLBACK;
    int fd = open(state.lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) return SOURCE_ERR_FALLBACK;
    state.index_fd = fd;
    fd = open(state.head_lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) {
        perror(state.head_lock);
        close(state.index_fd);
        unlink(state.lock);
        return 1;
    }
    bool ready = dprintf(fd, "ref: %s\n", ref) > 0;
    if (close(fd) || !ready) {
        perror(state.head_lock);
        unlink(state.head_lock);
        close(state.index_fd);
        unlink(state.lock);
        return 1;
    }
    source_odb odb;
    int rc = SOURCE_ERR_FALLBACK;
    if (!source_odb_open(&odb, repo.common_dir, cfg.hash_alg)) {
        rc = switch_locked(&state, &odb, branch);
        source_odb_close(&odb);
    }
    if (state.head_lock[0]) unlink(state.head_lock);
    if (state.index_fd >= 0) close(state.index_fd);
    if (state.lock[0]) unlink(state.lock);
    return rc;
}

static int interruptible_switch(const char *branch) {
    struct sigaction action = {0}, old_int, old_term;
    action.sa_handler = cancel_switch;
    sigemptyset(&action.sa_mask);
    cancelled = 0;
    if (sigaction(SIGINT, &action, &old_int)) return 1;
    int rc = 1;
    if (!sigaction(SIGTERM, &action, &old_term)) {
        rc = native_switch(branch);
        sigaction(SIGTERM, &old_term, NULL);
    }
    sigaction(SIGINT, &old_int, NULL);
    return cancelled ? 128 + cancelled : rc;
}

int source_cmd_switch(int argc, char **argv) {
    bool quiet = false, json = false, delegate = false;
    const char *branch = NULL;
    int out = 1;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        if (!strcmp(arg, "--json")) {
            json = true;
            continue;
        }
        argv[out++] = arg;
        if (!strcmp(arg, "-q") || !strcmp(arg, "--quiet")) quiet = true;
        else if (*arg == '-' || branch) delegate = true;
        else branch = arg;
    }
    argv[out] = NULL;
    if (!delegate && branch) {
        int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cwd >= 0) {
            int rc = interruptible_switch(branch);
            if (rc == SOURCE_ERR_FALLBACK && fchdir(cwd)) rc = 1;
            close(cwd);
            if (rc != SOURCE_ERR_FALLBACK) {
                if (!rc && json) {
                    source_buf buf = {0};
                    source_json_append_escaped(&buf, branch);
                    printf("{\"branch\":%s}\n", buf.data);
                    source_buf_free(&buf);
                } else if (!rc && !quiet) fprintf(stderr, "Switched to branch '%s'\n", branch);
                return rc < 0 ? 1 : rc;
            }
        }
    }
    argv[-1] = "git";
    execvp("git", argv - 1);
    return 127;
}
