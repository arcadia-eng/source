#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "edit.h"
#include "config.h"
#include "deflate.h"
#include "tree.h"
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct {
    source_pattern_rule *rules;
    size_t count;
} patterns;

typedef struct folder folder;
struct folder {
    folder *parent, *next;
    const char *path;
    size_t len;
    int fd;
    bool ignored, walked, obstructed;
    patterns ignore;
};

typedef struct {
    source_index_entry entry, *old;
    int parent;
    bool written;
} job;

typedef struct {
    source_repo repo;
    source_config cfg;
    source_odb odb;
    source_index idx;
    patterns info, global;
    folder *dirs[256];
    job *jobs;
    size_t count, cap, staged, removed, written;
    unsigned rules;
    atomic_size_t next;
    atomic_bool failed;
    bool all, update, force, json, batch, additions;
} stage;

static bool read_input(int fd, source_buf *buf) {
    for (;;) {
        if (source_buf_reserve(buf, 8192)) return false;
        ssize_t n = read(fd, buf->data + buf->len, 8192);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            buf->data[buf->len] = 0;
            return !n;
        }
        buf->len += (size_t)n;
    }
}

static bool load_ignore(stage *s, int parent, const char *name, patterns *p) {
    if (s->force || s->update) return true;
    int fd = openat(parent, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT;
    source_buf raw = {0};
    bool ok = read_input(fd, &raw);
    close(fd);
    unsigned flags = SOURCE_RULE_SPARSE_MODE | (s->cfg.ignore_case ? SOURCE_RULE_IGNORE_CASE : 0u);
    if (ok) ok = !source_parse_pattern_rules((uint8_t *)raw.data, raw.len, flags, &p->rules, &p->count, NULL);
    source_buf_free(&raw);
    for (size_t i = 0; ok && i < p->count; i++)
        ok = !source_has_complex_wildmatch(p->rules[i].pat, p->rules[i].pat_len, s->cfg.ignore_case);
    return ok;
}

static bool excluded(stage *s, folder *d, const char *path, bool dir) {
    if (d->ignored) return true;
    char lower[SOURCE_PATH_MAX];
    if (s->cfg.ignore_case) {
        size_t len = strlen(path);
        memcpy(lower, path, len + 1);
        source_ascii_tolower_buf(lower, len);
        path = lower;
    }
    int match = 0;
    for (; d && !match; d = d->parent) {
        const char *rel = path + d->len + (d->len != 0);
        match = source_pattern_last_match(rel, dir, d->ignore.rules, d->ignore.count);
    }
    if (!match) match = source_pattern_last_match(path, dir, s->info.rules, s->info.count);
    if (!match) match = source_pattern_last_match(path, dir, s->global.rules, s->global.count);
    return match > 0;
}

static bool absent(int fd, const char *path) {
    struct stat st;
    return fstatat(fd, path, &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
}

static source_index_entry *tracked(stage *s, const char *path, size_t len) {
    size_t i = source_index_lower_bound(&s->idx, path, len);
    if (i == s->idx.count) return NULL;
    source_index_entry *e = &s->idx.entries[i];
    return e->path_len == len && !memcmp(e->path, path, len) ? e : NULL;
}

static folder *directory(stage *s, const char *path, size_t len) {
    unsigned h = 0;
    for (size_t i = 0; i < len; i++) h = h * 31 + (unsigned char)path[i];
    folder **bucket = &s->dirs[h & 255];
    for (folder *d = *bucket; d; d = d->next)
        if (d->len == len && !memcmp(d->path, path, len)) return d;
    const char *name = source_arena_strndup(&s->idx.arena, path, len);
    folder *d = source_arena_alloc(&s->idx.arena, sizeof(*d), _Alignof(folder));
    if (!name || !d) return NULL;
    const char *base = source_edit_leaf(name);
    folder *parent = NULL;
    if (len) {
        parent = directory(s, name, base == name ? 0 : (size_t)(base - name - 1));
        if (!parent) return NULL;
    }
    *d = (folder){.next = *bucket, .parent = parent, .path = name, .len = len, .fd = -1};
    *bucket = d;
    if (parent && parent->fd < 0) {
        d->obstructed = parent->obstructed;
        return d;
    }
    d->fd = openat(parent ? parent->fd : AT_FDCWD, parent ? base : s->repo.top_level,
                   O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (d->fd < 0) {
        d->obstructed = errno == ENOTDIR || errno == ELOOP;
        return parent && (errno == ENOENT || d->obstructed) ? d : NULL;
    }
    if (parent) {
        source_index_entry *old = tracked(s, name, len);
        if ((old && old->mode) || !absent(d->fd, ".git")) return NULL;
        d->ignored = excluded(s, parent, name, true);
    }
    s->rules |= source_edit_attr_file(d->fd, ".gitattributes");
    if ((s->rules & SOURCE_ATTR_RULE_CHECKOUT) || !load_ignore(s, d->fd, ".gitignore", &d->ignore)) return NULL;
    return d;
}

static folder *parent_of(stage *s, const char *path) {
    const char *base = source_edit_leaf(path);
    return directory(s, path, base == path ? 0 : (size_t)(base - path - 1));
}

static bool queue_file(stage *s, folder *d, const char *path, const struct stat *st, source_index_entry *old) {
    if (!S_ISREG(st->st_mode) && !S_ISLNK(st->st_mode)) return false;
    if (source_str_eq_ci(source_edit_leaf(path), ".gitmodules")) return false;
    if (!old) s->additions = true;
    if (old && source_index_entry_is_certifiable(old, &s->idx.index_mtime) &&
        source_index_entry_matches_stat(old, st, true, s->cfg.file_mode)) return true;
    if (st->st_size < 0 || st->st_size > 64 * 1024 * 1024) return false;
    if (!source_vec_grow((void **)&s->jobs, &s->cap, s->count + 1, sizeof(job), 32)) return false;
    job *j = &s->jobs[s->count++];
    *j = (job){.parent = d->fd, .old = old};
    source_index_entry *e = &j->entry;
    e->path_len = (uint32_t)strlen(path);
    e->path = old ? old->path : source_arena_strndup(&s->idx.arena, path, e->path_len);
    bool exec = s->cfg.file_mode ? (st->st_mode & 0100) != 0 : old && old->mode == 0100755;
    e->mode = S_ISLNK(st->st_mode) ? 0120000u : exec ? 0100755u : 0100644u;
    source_index_entry_set_stat(e, st);
    return e->path != NULL;
}

static bool refresh(stage *s, source_index_entry *e) {
    if (!e->mode) return true;
    folder *d = parent_of(s, e->path);
    if (!d) return false;
    struct stat st;
    if (d->fd >= 0) {
        if (!fstatat(d->fd, source_edit_leaf(e->path), &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISDIR(st.st_mode)) return queue_file(s, d, e->path, &st, e);
        } else if (errno != ENOENT) return false;
    }
    if (source_str_eq_ci(source_edit_leaf(e->path), ".gitattributes")) return false;
    e->mode = 0;
    s->removed++;
    return true;
}

static bool walk(stage *s, folder *d, char *path) {
    if (!d || d->fd < 0 || d->ignored) return false;
    if (d->walked) return true;
    d->walked = true;
    DIR *dir = source_opendir_at(d->fd, ".");
    if (!dir) return false;
    bool ok = true;
    size_t off = d->len + (d->len != 0);
    if (d->len) path[d->len] = '/';
    while (ok) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            ok = !errno;
            break;
        }
        const char *base = ent->d_name;
        if (source_is_dot_dir(base) || !strcmp(base, ".git")) continue;
        size_t len = off + strlen(base);
        if (len >= SOURCE_PATH_MAX || source_str_eq_ci(base, ".git")) {
            ok = false;
            break;
        }
        memcpy(path + off, base, len - off + 1);
        source_index_entry *old = tracked(s, path, len);
        if (old && old->mode) continue;
        struct stat st;
        if (fstatat(d->fd, base, &st, AT_SYMLINK_NOFOLLOW)) {
            ok = false;
            break;
        }
        bool child = S_ISDIR(st.st_mode);
        if (excluded(s, d, path, child)) continue;
        ok = child ? walk(s, directory(s, path, len), path) : queue_file(s, d, path, &st, NULL);
    }
    path[d->len] = 0;
    closedir(dir);
    return ok;
}

static bool select_path(stage *s, const char *prefix, const char *arg) {
    if (!*arg || *arg == ':' || strpbrk(arg, "*?[\\")) return false;
    while (!strncmp(arg, "./", 2)) arg += 2;
    char path[SOURCE_PATH_MAX];
    if (!strcmp(arg, ".")) arg = "";
    if (*arg == '/' || snprintf(path, sizeof(path), "%s%s%s", prefix, *prefix && *arg ? "/" : "", arg) >= SOURCE_PATH_MAX)
        return false;
    size_t len = strlen(path);
    bool slash = len && path[len - 1] == '/';
    if (slash) path[--len] = 0;
    if (len && !source_path_is_safe(path, len)) return false;
    source_index_entry *old = len ? tracked(s, path, len) : NULL;
    folder *d = parent_of(s, path);
    if (!d || d->obstructed) return false;
    if (old && (slash || !refresh(s, old))) return false;
    if (old && old->mode) return true;
    size_t n = len;
    if (len) path[n++] = '/';
    size_t start = len ? source_index_lower_bound(&s->idx, path, n) : 0;
    size_t i = start;
    for (; i < s->idx.count && !strncmp(s->idx.entries[i].path, path, n); i++) {
        if (!refresh(s, &s->idx.entries[i])) return false;
    }
    path[len] = 0;
    bool matched = i > start || old || !len;
    if (s->update) return matched;
    if (!len) return walk(s, d, path);
    if (d->fd < 0) return matched;
    struct stat st;
    if (fstatat(d->fd, source_edit_leaf(path), &st, AT_SYMLINK_NOFOLLOW)) return matched && errno == ENOENT;
    bool dir = S_ISDIR(st.st_mode);
    if (excluded(s, d, path, dir)) return matched;
    if (dir) return walk(s, directory(s, path, len), path);
    return !slash && queue_file(s, d, path, &st, NULL);
}

static bool collect(stage *s, char **args, const source_buf *input) {
    char cwd[SOURCE_PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)) || !source_path_is_within(s->repo.top_level, cwd)) return false;
    const char *prefix = cwd + strlen(s->repo.top_level);
    if (*prefix == '/') prefix++;
    if (!*args && !input->len) return (!s->all && !s->update) || select_path(s, "", ".");
    for (; *args; args++)
        if (!select_path(s, prefix, *args)) return false;
    for (size_t i = 0; i < input->len; i += strlen(input->data + i) + 1)
        if (!select_path(s, prefix, input->data + i)) return false;
    return true;
}

static bool process_file(stage *s, job *j, source_buf *raw, source_buf *z) {
    source_index_entry *e = &j->entry;
    size_t size = e->file_size;
    source_buf_reset(raw);
    if (source_buf_appendf(raw, "blob %zu", size) || source_buf_append_ch(raw, 0) || source_buf_reserve(raw, size))
        return false;
    char *data = raw->data + raw->len;
    const char *base = source_edit_leaf(e->path);
    struct stat st;
    if (e->mode == 0120000) {
        if (readlinkat(j->parent, base, data, size + 1) != (ssize_t)size ||
            fstatat(j->parent, base, &st, AT_SYMLINK_NOFOLLOW)) return false;
    } else {
        int fd = openat(j->parent, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        size_t pos = 0;
        while (pos < size) {
            ssize_t n = read(fd, data + pos, size - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += (size_t)n;
        }
        bool ok = pos == size && !fstat(fd, &st);
        close(fd);
        if (!ok) return false;
    }
    if (!source_index_entry_matches_stat(e, &st, true, s->cfg.file_mode)) return false;
    if ((s->rules & SOURCE_ATTR_RULE_TEXT_CLEAN) && memchr(data, '\r', size)) return false;
    raw->len += size;
    source_hash_ctx hash;
    source_hash_init(&hash, s->cfg.hash_alg, true);
    source_hash_update(&hash, raw->data, raw->len);
    if (source_hash_final(&hash, &e->oid)) return false;
    if (source_str_eq_ci(base, ".gitattributes"))
        return j->old && j->old->mode == e->mode && source_oid_eq(&j->old->oid, &e->oid);
    return source_odb_has(&s->odb, &e->oid) ||
           source_write_loose(s->odb.objects_dir, &e->oid, raw, z, &j->written);
}

static void *worker(void *data) {
    stage *s = data;
    source_buf raw = {0}, z = {0};
    while (!atomic_load(&s->failed)) {
        size_t i = atomic_fetch_add(&s->next, 1);
        if (i >= s->count) break;
        if (!process_file(s, &s->jobs[i], &raw, &z)) atomic_store(&s->failed, true);
    }
    source_buf_free(&z);
    source_buf_free(&raw);
    return NULL;
}

static int compare_jobs(const void *a, const void *b) {
    return strcmp(((const job *)a)->entry.path, ((const job *)b)->entry.path);
}

typedef struct spelling spelling;
struct spelling {
    spelling *next;
    const char *path;
    size_t len;
};

static bool unambiguous(stage *s) {
    size_t buckets = s->count * 2 + 1;
    spelling **table = calloc(buckets, sizeof(*table));
    if (!table) return false;
    bool ok = true;
    for (size_t i = 0; ok && i < s->count + s->idx.count; i++) {
        const char *path = i < s->count ? s->jobs[i].entry.path : s->idx.entries[i - s->count].path;
        unsigned hash = 0;
        for (size_t k = 0;; k++) {
            unsigned char c = (unsigned char)path[k];
            if (!c || c == '/') {
                spelling **head = &table[hash % buckets];
                spelling *p = *head;
                while (p && (k != p->len || strncasecmp(path, p->path, k))) p = p->next;
                if (p) ok = !memcmp(path, p->path, k);
                else if (i < s->count) {
                    p = source_arena_alloc(&s->idx.arena, sizeof(*p), _Alignof(spelling));
                    if (!p) ok = false;
                    else {
                        *p = (spelling){*head, path, k};
                        *head = p;
                    }
                }
                if (!ok || !c) break;
            }
            hash = hash * 31 + (c | 32u);
        }
    }
    free(table);
    return ok;
}

static bool store_files(stage *s) {
    if (!s->count) return true;
    qsort(s->jobs, s->count, sizeof(job), compare_jobs);
    size_t n = 1;
    for (size_t i = 1; i < s->count; i++) {
        if (compare_jobs(s->jobs + i, s->jobs + n - 1)) s->jobs[n++] = s->jobs[i];
    }
    s->count = n;
    if (s->additions && s->cfg.ignore_case && !unambiguous(s)) return false;
    if (source_odb_open(&s->odb, s->repo.common_dir, s->cfg.hash_alg)) return false;
    pthread_t threads[7];
    size_t workers = (size_t)source_cpu_count(), started = 0;
    while (started < 7 && started + 1 < workers && (started + 1) * 4 < n) {
        if (pthread_create(&threads[started], NULL, worker, s)) break;
        started++;
    }
    worker(s);
    while (started) pthread_join(threads[--started], NULL);
    source_odb_close(&s->odb);
    return !atomic_load(&s->failed);
}

static bool merge(stage *s) {
    source_index *idx = &s->idx;
    size_t added = 0;
    for (size_t i = 0; i < s->count; i++) {
        job *j = &s->jobs[i];
        source_index_entry *e = &j->entry;
        s->written += j->written;
        if (!j->old) s->jobs[added++].entry = *e;
        else {
            if (e->mode != j->old->mode || !source_oid_eq(&e->oid, &j->old->oid)) s->staged++;
            *j->old = *e;
        }
    }
    if (s->removed) {
        size_t kept = 0;
        for (size_t i = 0; i < idx->count; i++) {
            if (idx->entries[i].mode) idx->entries[kept++] = idx->entries[i];
        }
        idx->count = kept;
    }
    if (!added) return true;
    s->staged += added;
    size_t n = idx->count + added;
    source_index_entry *entries = realloc(idx->entries, n * sizeof(*entries));
    if (!entries) return false;
    idx->entries = entries;
    size_t i = idx->count;
    idx->count = n;
    while (added) {
        source_index_entry *e = &s->jobs[added - 1].entry;
        if (i && strcmp(entries[i - 1].path, e->path) > 0) entries[--n] = entries[--i];
        else {
            entries[--n] = *e;
            added--;
        }
    }
    return true;
}

static bool supported_index(stage *s, const char *path) {
    source_index *idx = &s->idx;
    int rc = source_index_read(path, s->cfg.hash_alg, idx);
    if (rc == SOURCE_ERR_NOTFOUND) {
        idx->version = s->cfg.index_version_explicit ? (uint32_t)s->cfg.index_version : 2;
        idx->arena.default_block_size = 32768;
        return true;
    }
    if (rc || !source_index_verified(idx, s->cfg.hash_alg)) return false;
    size_t end = idx->mmap_len - source_oid_rawsz(s->cfg.hash_alg);
    for (size_t i = idx->entries_end; i < end; i += 8u + (size_t)source_get_be32(idx->mmap_base + i + 4)) {
        const uint8_t *ext = idx->mmap_base + i;
        if (memcmp(ext, "TREE", 4) && memcmp(ext, "EOIE", 4) && memcmp(ext, "IEOT", 4) && memcmp(ext, "UNTR", 4))
            return false;
    }
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = &idx->entries[i];
        if (e->flags & ~SOURCE_CE_NAMEMASK || (e->mode != 0100644 && e->mode != 0100755 && e->mode != 0120000) ||
            !source_path_is_safe(e->path, e->path_len) ||
            (!strcmp(source_edit_leaf(e->path), ".gitattributes") && !source_joined_stat(s->repo.top_level, e->path, NULL, false)) ||
            (i && strcmp(idx->entries[i - 1].path, e->path) >= 0)) return false;
        if (!source_index_entry_is_certifiable(e, &idx->index_mtime)) e->file_size = 0;
    }
    return true;
}

static bool supported_repo(stage *s) {
    source_repo *r = &s->repo;
    source_config *c = &s->cfg;
    source_config_extra x;
    if (source_repo_env() || source_env_any("GIT_INDEX_FILE\0GIT_INDEX_VERSION\0GIT_OBJECT_DIRECTORY\0GIT_ATTR_SOURCE\0"
            "GIT_LITERAL_PATHSPECS\0GIT_GLOB_PATHSPECS\0GIT_NOGLOB_PATHSPECS\0GIT_ICASE_PATHSPECS\0") ||
        source_repo_discover(NULL, r) || r->is_bare ||
        source_config_load(r->git_dir, r->common_dir, r->top_level, NULL, c, &x) ||
        c->is_bare || c->has_reftable || c->sparse_checkout ||
        c->has_promisor || c->has_fsmonitor || c->has_config_hooks || c->has_include_if || !c->symlinks ||
        x.has_attr_tree || x.has_worktree || x.has_invalid_config || x.ignore_stat || x.shared_repository || x.split_index)
        return false;
    char path[SOURCE_PATH_MAX];
    s->rules = source_edit_attr_rules(r, c);
    if (s->rules & SOURCE_ATTR_RULE_CHECKOUT) return false;
    if (c->hooks_path[0]) {
        if (!source_path_join_rel(r->top_level, c->hooks_path, path, sizeof(path))) return false;
    } else if (source_path_join(path, sizeof(path), r->common_dir, "hooks")) return false;
    if (source_path_join(path, sizeof(path), path, "post-index-change") || !access(path, X_OK)) return false;
    if (c->excludes_file[0]) {
        if (!source_path_join_rel(r->top_level, c->excludes_file, path, sizeof(path)) ||
            !load_ignore(s, AT_FDCWD, path, &s->global)) return false;
    } else if (source_xdg_git_path("ignore", path, sizeof(path)) && !load_ignore(s, AT_FDCWD, path, &s->global)) return false;
    return !source_path_join(path, sizeof(path), r->common_dir, "info/exclude") &&
           load_ignore(s, AT_FDCWD, path, &s->info);
}

static int transaction(stage *s, char **args, const source_buf *input) {
    char index[SOURCE_PATH_MAX], lock[SOURCE_PATH_MAX];
    if (source_path_join(index, sizeof(index), s->repo.git_dir, "index") ||
        source_path_join(lock, sizeof(lock), s->repo.git_dir, "index.lock")) return -1;
    int fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    bool ok = supported_index(s, index) && collect(s, args, input);
    bool changed = s->count || s->removed;
    if (ok && changed) ok = store_files(s) && merge(s) && !source_index_write_locked(fd, s->cfg.hash_alg, &s->idx, false);
    if (close(fd)) ok = false;
    if (source_finish_lock(lock, index, ok && changed) || !ok) return -1;
    if (s->json) printf("{\"staged\":%zu,\"removed\":%zu,\"blobs_written\":%zu}\n", s->staged, s->removed, s->written);
    return 0;
}

static bool restore_input(stage *s, const source_buf *input) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof(path), s->repo.git_dir, "tmp_paths_XXXXXX")) return false;
    int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);
    bool ok = !source_write_all(fd, input->data, input->len) && !lseek(fd, 0, SEEK_SET) && !dup2(fd, STDIN_FILENO);
    close(fd);
    return ok;
}

int source_edit_stage(int argc, char **argv) {
    stage s = {0};
    bool nul = false, supported = true;
    int i = 2;
    while (i < argc && argv[i][0] == '-') {
        const char *arg = argv[i++];
        if (!strcmp(arg, "--")) break;
        if (!strcmp(arg, "--json")) {
            s.json = true;
            memmove(argv + i - 1, argv + i, (size_t)(argc - i + 1) * sizeof(*argv));
            i--;
            argc--;
        } else if (!strcmp(arg, "-A") || !strcmp(arg, "--all")) s.all = true;
        else if (!strcmp(arg, "-u") || !strcmp(arg, "--update")) s.update = true;
        else if (!strcmp(arg, "-f") || !strcmp(arg, "--force")) s.force = true;
        else if (!strcmp(arg, "--pathspec-from-file=-")) s.batch = true;
        else if (!strcmp(arg, "--pathspec-file-nul")) nul = true;
        else supported = false;
    }
    if (!supported || s.batch != nul || (s.batch && i != argc) || (s.all && s.update)) return -1;
    int rc = -1;
    source_buf input = {0};
    if (supported_repo(&s)) {
        source_bump_nofile();
        if (s.batch && !read_input(STDIN_FILENO, &input)) rc = 128;
        else rc = transaction(&s, argv + i, &input);
    }
    for (size_t k = 0; k < 256; k++) {
        for (folder *d = s.dirs[k]; d; d = d->next) {
            if (d->fd >= 0) close(d->fd);
            source_free_pattern_rules(d->ignore.rules, d->ignore.count);
        }
    }
    if (rc < 0 && input.len && !restore_input(&s, &input)) rc = 128;
    source_buf_free(&input);
    source_free_pattern_rules(s.global.rules, s.global.count);
    source_free_pattern_rules(s.info.rules, s.info.count);
    source_index_free(&s.idx);
    free(s.jobs);
    return rc;
}
