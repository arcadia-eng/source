#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#include <copyfile.h>
#endif

#include "clone.h"
#include "cow.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define HEADS "refs/heads/"
#define TAGS "refs/tags/"

extern const char *source_clone_filter;

static int compare_refs(const void *a, const void *b) {
    const source_fetch_ref_update *x = a, *y = b;
    return strcmp(x->remote_ref, y->remote_ref);
}

static int add_local_ref(source_clone *c, size_t *capacity, size_t loose, const char *name, const char *hex) {
    if (strlen(name) >= sizeof c->refs->remote_ref || !source_refs_is_valid_branch_name(name) ||
        !source_vec_grow((void **)&c->refs, capacity, c->count + 1, sizeof *c->refs, 8)) return -1;
    source_fetch_ref_update *u = &c->refs[c->count];
    *u = (source_fetch_ref_update){.is_tag = !strncmp(name, TAGS, sizeof TAGS - 1)};
    strcpy(u->remote_ref, name);
    if (loose && bsearch(u, c->refs, loose, sizeof *u, compare_refs)) return 0;
    if (source_oid_from_hex(hex, strlen(hex), c->odb->hash_alg, &u->new_oid) || source_oid_is_zero(&u->new_oid)) return -1;
    c->count++;
    return 0;
}

static int loose_refs(source_clone *c, size_t *capacity, const char *git, int parent, const char *entry, char *name) {
    DIR *d = source_opendir_at(parent, entry);
    if (!d) return errno == ENOENT && parent == AT_FDCWD ? 0 : -1;
    size_t n = strlen(name);
    int rc = 0;
    while (!rc) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) rc = -1;
            break;
        }
        size_t len = strlen(e->d_name);
        if (*e->d_name == '.' || (len >= 5 && !strcmp(e->d_name + len - 5, ".lock"))) continue;
        name[n] = 0;
        struct stat st;
        if (source_path_join(name, sizeof c->refs->remote_ref, name, e->d_name) ||
            fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) rc = -1;
        else if (S_ISDIR(st.st_mode)) rc = loose_refs(c, capacity, git, dirfd(d), e->d_name, name);
        else if (S_ISREG(st.st_mode)) {
            char *hex = source_read_joined_trimmed_alloc(git, name);
            rc = hex ? add_local_ref(c, capacity, 0, name, hex) : -1;
            free(hex);
        } else rc = -1;
    }
    closedir(d);
    return rc;
}

static int local_refs(source_clone *c, const char *git) {
    size_t capacity = 0;
    for (const char *p = "refs/heads\0refs/tags\0"; *p; p += strlen(p) + 1) {
        char path[SOURCE_PATH_MAX], name[sizeof c->refs->remote_ref];
        strcpy(name, p);
        if (source_path_join(path, sizeof path, git, name) || loose_refs(c, &capacity, git, AT_FDCWD, path, name)) return -1;
    }
    size_t loose = c->count;
    if (loose) qsort(c->refs, loose, sizeof *c->refs, compare_refs);
    uint8_t *raw;
    size_t len;
    int rc = source_read_joined_file(git, "packed-refs", &raw, &len);
    if (rc) return rc == SOURCE_ERR_NOTFOUND ? 0 : -1;
    char *rest = (char *)raw, *line;
    while ((line = strsep(&rest, "\n"))) {
        if (!*line || *line == '#' || *line == '^') continue;
        char *name = strchr(line, ' ');
        if (!name) {
            rc = -1;
            break;
        }
        *name++ = 0;
        if (strncmp(name, HEADS, sizeof HEADS - 1) && strncmp(name, TAGS, sizeof TAGS - 1)) continue;
        rc = add_local_ref(c, &capacity, loose, name, line);
        if (rc) break;
    }
    free(raw);
    return rc;
}

static int copy_object(const char *src, const char *dst, const struct stat *st) {
    if (!S_ISREG(st->st_mode)) return -1;
    int rc = source_cow_clone_file_simple(src, dst, st->st_mode & 0777u);
#ifdef __APPLE__
    if (rc) rc = copyfile(src, dst, NULL, COPYFILE_DATA | COPYFILE_EXCL | COPYFILE_NOFOLLOW);
#endif
    struct stat copy;
    return rc || lstat(dst, &copy) || !S_ISREG(copy.st_mode) || copy.st_size != st->st_size;
}

static int copy_objects(const char *from, const char *to, size_t hex, const char *subdir) {
    DIR *d = source_opendir_at(AT_FDCWD, from);
    if (!d) return -1;
    int rc = 0;
    while (!rc) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) rc = -1;
            break;
        }
        const char *name = e->d_name;
        if (source_is_dot_dir(name)) continue;
        struct stat st;
        if (fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW) || S_ISLNK(st.st_mode)) {
            rc = -1;
            break;
        }
        size_t n = strlen(name);
        if (!subdir) {
            if (strcmp(name, "pack") && (n != 2 || strspn(name, "0123456789abcdef") != 2)) continue;
        } else if (!strcmp(subdir, "pack")) {
            const char *ext = strrchr(name, '.');
            if (ext && !strcmp(ext, ".promisor")) {
                rc = SOURCE_ERR_FALLBACK;
                break;
            }
            if (!ext || source_word_index(ext, ".pack\0.idx\0.rev\0") < 0) continue;
        } else if (n != hex - 2 || strspn(name, "0123456789abcdef") != n) continue;
        char src[SOURCE_PATH_MAX], dst[SOURCE_PATH_MAX];
        if (source_path_join(src, sizeof src, from, name) || source_path_join(dst, sizeof dst, to, name)) rc = -1;
        else if (subdir) rc = copy_object(src, dst, &st);
        else if (!S_ISDIR(st.st_mode) || mkdir(dst, 0777)) rc = -1;
        else rc = copy_objects(src, dst, hex, name);
    }
    closedir(d);
    return rc;
}

int source_clone_local(source_clone *c, const char *git, const char *dir, source_hash_alg alg) {
    char src[SOURCE_PATH_MAX];
    if (!source_read_head_symref(git, c->local_head, sizeof c->local_head, NULL, 0) ||
        !source_refs_is_valid_branch_name(c->local_head)) return SOURCE_ERR_FALLBACK;
    c->head = c->local_head;
    if (!c->branch) c->branch = c->head;
    if (!source_refs_is_valid_branch_name(c->branch) || strpbrk(c->branch, "\"#;")) return -1;
    if (source_path_join(src, sizeof src, git, "objects")) return -1;
    if (source_odb_prepare(c->odb, dir, alg) || local_refs(c, git)) return -1;
    int rc = copy_objects(src, c->odb->objects_dir, source_oid_hexsz(alg), NULL);
    if (rc) return rc;
    if (source_odb_index(c->odb)) return -1;
    for (size_t i = 0; i < c->count; i++) {
        source_obj_type type;
        if (source_odb_read_header(c->odb, &c->refs[i].new_oid, &type) ||
            (!c->refs[i].is_tag && type != SOURCE_OBJ_COMMIT)) return -1;
    }
    return 0;
}

typedef struct {
    source_odb *odb;
    int root;
    source_index_entry *entries;
    size_t count;
    atomic_size_t next;
    atomic_bool failed;
} checkout_queue;

static void *checkout_worker(void *arg) {
    checkout_queue *q = arg;
    while (!atomic_load(&q->failed)) {
        size_t i = atomic_fetch_add(&q->next, 1);
        if (i >= q->count) break;
        source_index_entry *e = &q->entries[i];
        source_target_entry t = {.mode = e->mode, .oid = e->oid};
        int rc = e->mode == 0160000 ? mkdirat(q->root, e->path, 0777) :
                 write_odb_entry_at(q->odb, q->root, e->path, &t, S_ISLNK(e->mode));
        if (rc) atomic_store(&q->failed, true);
        else if (t.has_stat) source_index_entry_set_stat(e, &t.out_stat);
    }
    return NULL;
}

static int checkout_files(source_odb *odb, int fd, source_index_entry *entries, size_t count) {
    enum { MAX_WORKERS = 10, FILES_PER_WORKER = 16 };
    checkout_queue q = {.odb = odb, .root = fd, .entries = entries, .count = count};
    pthread_t workers[MAX_WORKERS - 1];
    int n = 0, cpus = source_cpu_count();
    while (n + 1 < MAX_WORKERS && n + 1 < cpus && (size_t)(n + 1) * FILES_PER_WORKER < count &&
           !pthread_create(&workers[n], NULL, checkout_worker, &q)) n++;
    checkout_worker(&q);
    while (n) pthread_join(workers[--n], NULL);
    return atomic_load(&q.failed) ? -1 : 0;
}

static int checkout(source_clone *c, const char *root, const char *dir) {
    source_odb *odb = c->odb;
    source_oid tree;
    if (source_refs_commit_tree(odb, &c->tip->new_oid, &tree, NULL, NULL)) return -1;
    source_diff diff = {0};
    int rc = source_tree_diff(odb, NULL, &tree, &(source_index){0}, &diff);
    char path[SOURCE_PATH_MAX];
    source_index_entry *entries = calloc(diff.count + 1, sizeof *entries);
    int fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (!entries || fd < 0) rc = -1;
    const char *prev = "";
    for (size_t i = 0; !rc && i < diff.count; i++) {
        entries[i] = diff.items[i].after;
        const char *name = entries[i].path;
        if (*c->local_head && (entries[i].mode == 0160000 || !strcmp(name, ".gitmodules"))) {
            rc = SOURCE_ERR_FALLBACK;
            break;
        }
        size_t j = 0;
        while (name[j] && name[j] == prev[j]) j++;
        prev = name;
        for (; name[j]; j++) {
            if (name[j] != '/') continue;
            memcpy(path, name, j);
            path[j] = 0;
            if (mkdirat(fd, path, 0777) && errno != EEXIST) {
                rc = -1;
                break;
            }
        }
    }
    if (!rc) rc = checkout_files(odb, fd, entries, diff.count);
    if (fd >= 0) close(fd);
    if (!rc) rc = source_path_join(path, sizeof path, dir, "index") ||
                  source_index_write(path, 2, odb->hash_alg, entries, diff.count, true);
    free(entries);
    source_diff_free(&diff);
    return rc;
}

static int save(source_buf *b, const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof path, dir, name) || source_mkdir_parent(path)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (fd < 0) return -1;
    int rc = source_write_all(fd, b->data, b->len);
    if (close(fd)) rc = -1;
    source_buf_reset(b);
    return rc;
}

static int setup(source_clone *c, source_buf *b, const char *dir, const char *url) {
    char probe[SOURCE_PATH_MAX];
    bool ignore_case = !source_path_join(probe, sizeof probe, dir, "OBJECTS") && !access(probe, F_OK);
    bool sha256 = c->odb->hash_alg == SOURCE_HASH_SHA256;
    bool extensions = sha256 || source_clone_filter;
    const char *pattern = c->single ? c->branch : "*";
    if (source_buf_appendf(b, "[core]\n\trepositoryformatversion = %d\n\tfilemode = true\n\tbare = %s\n%s%s"
#ifdef __APPLE__
                           "\tprecomposeunicode = true\n"
#endif
                           "%s%s", extensions, c->bare ? "true" : "false",
                           c->bare ? "" : "\tlogallrefupdates = true\n", ignore_case ? "\tignorecase = true\n" : "",
                           extensions ? "[extensions]\n" : "", sha256 ? "\tobjectformat = sha256\n" : "")) return -1;
    if (source_clone_filter && source_buf_appendf(b, "\tpartialclone = %s\n", c->origin)) return -1;
    if (c->bare && source_clone_filter && !strcmp(source_clone_filter, "tree:0") &&
        source_buf_append_str(b, "[log]\n\tmailmap = false\n")) return -1;
    if (source_buf_appendf(b, "[remote \"%s\"]\n\turl = %s\n", c->origin, url)) return -1;
    if (source_clone_filter && source_buf_appendf(b, "\tpromisor = true\n\tpartialclonefilter = %s\n", source_clone_filter))
        return -1;
    bool detached = c->tip && c->tip->is_tag;
    if (!c->bare) {
        if (detached && c->single) {
            const char *tag = c->tip->remote_ref;
            if (source_buf_appendf(b, "\tfetch = +%s:%s\n", tag, tag)) return -1;
        } else if (source_buf_appendf(b, "\tfetch = +" HEADS "%s:%s%s\n", pattern, c->tracking, pattern)) return -1;
        if (!detached && source_buf_appendf(b, "[branch \"%s\"]\n\tremote = %s\n\tmerge = " HEADS "%s\n",
                                            c->branch, c->origin, c->branch)) return -1;
    }
    if (save(b, dir, "config")) return -1;
    if (detached) {
        source_oid commit;
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&c->tip->new_oid, hex);
        if (source_refs_resolve_commitish(dir, dir, dir, c->odb, hex, &commit, NULL, NULL, 0)) return -1;
        source_oid_to_hex(&commit, hex);
        if (source_buf_appendf(b, "%s\n", hex)) return -1;
    } else if (source_buf_appendf(b, "ref: " HEADS "%s\n", c->branch)) return -1;
    if (save(b, dir, "HEAD")) return -1;
    if (!c->tip) return 0;
    bool symref = !c->bare && c->head;
    if (symref && (source_path_join(probe, sizeof probe, c->tracking, "HEAD") ||
                   source_buf_appendf(b, "ref: %s%s\n", c->tracking, c->head) || save(b, dir, probe))) return -1;
    if (source_buf_append_str(b, "# pack-refs with: sorted \n")) return -1;
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        const char *ref = u->remote_ref;
        bool track = !c->bare && !u->is_tag;
        if (track) {
            ref += sizeof HEADS - 1;
            if (symref && !strncmp(ref, "HEAD", 4) && (!ref[4] || ref[4] == '/')) return -1;
        }
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&u->new_oid, hex);
        if (source_buf_appendf(b, "%s %s%s\n", hex, track ? c->tracking : "", ref)) return -1;
    }
    if (save(b, dir, "packed-refs")) return -1;
    if (c->bare || detached) return 0;
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&c->tip->new_oid, hex);
    return source_buf_appendf(b, "%s\n", hex) || save(b, dir, c->tip->remote_ref);
}

static int populate(source_clone *c, const char *root, const char *url, char *dir) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(dir, SOURCE_PATH_MAX, root, c->bare ? "." : ".git")) return -1;
    for (const char *p = HEADS "\0refs/tags\0objects\0"; *p; p += strlen(p) + 1)
        if (source_path_join(path, sizeof path, dir, p) || source_mkdir_p(path, 0777)) return -1;
    bool requested = c->branch != NULL;
    int rc = source_clone_fetch(c);
    if (rc) return rc;
    if (c->count) qsort(c->refs, c->count, sizeof *c->refs, compare_refs);
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        if (i && !compare_refs(u, u - 1)) return -1;
        char *name = u->remote_ref + (u->is_tag ? 10 : 11);
        for (char *p = strchr(name, '/'); p; p = strchr(p + 1, '/')) {
            *p = 0;
            if (bsearch(u, c->refs, i, sizeof *u, compare_refs)) return -1;
            *p = '/';
        }
        if (!c->tip && (!u->is_tag || requested) && !strcmp(name, c->branch)) c->tip = u;
    }
    if ((requested || c->count) && !c->tip) return -1;
    if (c->tip && !c->bare && !c->skip) {
        rc = checkout(c, root, dir);
        if (rc) return rc;
    }
    source_buf b = {0};
    rc = setup(c, &b, dir, url);
    source_buf_free(&b);
    return rc;
}

int source_cmd_clone(source_clone *c, source_net_url *u, const char *dest, char *dir) {
    char absolute[SOURCE_PATH_MAX], name[SOURCE_PATH_MAX];
    if (u->scheme == SOURCE_NET_LOCAL && *u->path != '/') {
        if (source_path_make_abs(u->path, absolute, sizeof absolute)) return -1;
        u->url = u->path = absolute;
    }
    struct stat st;
    if (u->scheme == SOURCE_NET_LOCAL && (!stat(u->path, &st) && !S_ISDIR(st.st_mode))) return SOURCE_ERR_FALLBACK;
    if (strpbrk(u->url, "\"\\\r\n#;")) return SOURCE_ERR_FALLBACK;
    char stage[SOURCE_PATH_MAX];
    if (!dest) {
        size_t n = source_path_trim_len(u->path);
        if (n >= 4 && !memcmp(u->path + n - 4, ".git", 4)) n -= 4;
        while (n && u->path[n - 1] == '/') n--;
        size_t start = n;
        while (start && u->path[start - 1] != '/') start--;
        if (n == start || n - start + sizeof ".git" > sizeof name) return SOURCE_ERR_FALLBACK;
        memcpy(name, u->path + start, n - start);
        strcpy(name + (n - start), c->bare ? ".git" : "");
        dest = name;
    }
    if (!*dest || source_path_dirname(dest, stage, sizeof stage) ||
        source_path_join(stage, sizeof stage, stage, ".src-clone-XXXXXX")) return SOURCE_ERR_FALLBACK;
    DIR *d = source_opendir_at(AT_FDCWD, dest);
    if (d) {
        struct dirent *e;
        do e = readdir(d); while (e && source_is_dot_dir(e->d_name));
        closedir(d);
        if (e) return source_error(c->json, "Destination is not empty", 128);
    }
    if (!mkdtemp(stage)) return SOURCE_ERR_FALLBACK;
    int rc = populate(c, stage, u->url, dir);
    if (!rc) rc = rename(stage, dest);
    if (rc) source_rm_rf(stage);
    if (rc && rc != SOURCE_ERR_FALLBACK) return source_error(c->json, "Clone failed", 128);
    if (!rc && c->json) puts("{\"ok\":true}");
    return rc;
}
