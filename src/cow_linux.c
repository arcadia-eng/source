#if defined(__linux__)
#define _GNU_SOURCE

#include "cow.h"
#include "hash.h"
#include "index.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef BCACHEFS_SUPER_MAGIC
#define BCACHEFS_SUPER_MAGIC 0xCA451A4EL
#endif

static const char *linux_fs_name(unsigned long magic) {
    switch (magic) {
        case (unsigned long)XFS_SUPER_MAGIC:
            return "xfs";
        case (unsigned long)BTRFS_SUPER_MAGIC:
            return "btrfs";
        case (unsigned long)BCACHEFS_SUPER_MAGIC:
            return "bcachefs";
        case (unsigned long)EXT4_SUPER_MAGIC:
            return "ext4";
        case (unsigned long)TMPFS_MAGIC:
            return "tmpfs";
        case (unsigned long)NFS_SUPER_MAGIC:
            return "nfs";
        case (unsigned long)OVERLAYFS_SUPER_MAGIC:
            return "overlayfs";
        default:
            return "unknown";
    }
}

static bool allow_copy_fallback_env(void) {
    const char *v = getenv("SOURCE_ALLOW_COPY_FALLBACK");
    return v != NULL && strcmp(v, "1") == 0;
}

static int copy_fd_all(int sfd, int dfd, off_t total_size) {
    loff_t off_in = 0;
    loff_t off_out = 0;
    off_t rem = total_size;
    while (rem > 0) {
        size_t chunk = (size_t)(rem > (off_t)(16 * 1024 * 1024) ? (16 * 1024 * 1024) : rem);
        ssize_t n = copy_file_range(sfd, &off_in, dfd, &off_out, chunk, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL) {
                uint8_t buf[65536];
                if (lseek(sfd, off_in, SEEK_SET) < 0 || lseek(dfd, off_out, SEEK_SET) < 0) {
                    return SOURCE_ERR_IO;
                }
                while (rem > 0) {
                    size_t want = (size_t)(rem > (off_t)sizeof(buf) ? (off_t)sizeof(buf) : rem);
                    ssize_t r = read(sfd, buf, want);
                    if (r < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        return SOURCE_ERR_IO;
                    }
                    if (r == 0) {
                        return SOURCE_ERR_IO;
                    }
                    if (source_write_all(dfd, buf, (size_t)r) != SOURCE_OK) {
                        return SOURCE_ERR_IO;
                    }
                    rem -= r;
                }
                return SOURCE_OK;
            }
            return SOURCE_ERR_IO;
        }
        if (n == 0) {
            return SOURCE_ERR_IO;
        }
        rem -= n;
    }
    return SOURCE_OK;
}

static bool probe_fiemap_shared(int fd) {
    size_t sz = sizeof(struct fiemap) + 4 * sizeof(struct fiemap_extent);
    struct fiemap *fm = calloc(1, sz);
    if (fm == NULL) {
        return false;
    }
    fm->fm_start = 0;
    fm->fm_length = FIEMAP_MAX_OFFSET;
    fm->fm_flags = FIEMAP_FLAG_SYNC;
    fm->fm_extent_count = 4;
    bool shared = false;
    if (ioctl(fd, FS_IOC_FIEMAP, fm) == 0) {
        for (uint32_t i = 0; i < fm->fm_mapped_extents && i < 4; i++) {
            if ((fm->fm_extents[i].fe_flags & FIEMAP_EXTENT_SHARED) != 0) {
                shared = true;
                break;
            }
        }
    }
    free(fm);
    return shared;
}

static int open_beneath_dir(int root_fd, const char *rel_dir, bool *use_openat2) {
    if (rel_dir == NULL || rel_dir[0] == '\0') {
        return fcntl(root_fd, F_DUPFD_CLOEXEC, 0);
    }
#if defined(SYS_openat2)
    if (*use_openat2) {
        struct open_how how;
        memset(&how, 0, sizeof(how));
        how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
        long fd = syscall(SYS_openat2, root_fd, rel_dir, &how, sizeof(how));
        if (fd >= 0) {
            return (int)fd;
        }
        if (errno == ENOSYS) {
            *use_openat2 = false;
        } else {
            return -1;
        }
    }
#else
    (void)use_openat2;
#endif
    int cur = fcntl(root_fd, F_DUPFD_CLOEXEC, 0);
    if (cur < 0) {
        return -1;
    }
    const char *p = rel_dir;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        char seg[NAME_MAX + 1];
        size_t slen = slash != NULL ? (size_t)(slash - p) : strlen(p);
        if (slen == 0 || slen > NAME_MAX || (p[0] == '.' && (slen == 1 || (slen == 2 && p[1] == '.')))) {
            close(cur);
            return -1;
        }
        memcpy(seg, p, slen);
        seg[slen] = '\0';
        int next = openat(cur, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(cur);
        if (next < 0) {
            return -1;
        }
        cur = next;
        if (slash == NULL) {
            break;
        }
        p = slash + 1;
    }
    return cur;
}

static int probe_linux(const char *donor_dir, const char *dest_parent_dir, bool diagnostics, source_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    out->case_sensitive = true;
    if (diagnostics) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
            out->rlimit_nofile = (long)rl.rlim_cur;
        }

        struct statfs sfs;
        if (statfs(dest_parent_dir, &sfs) == 0) {
            snprintf(out->fs_type, sizeof(out->fs_type), "%s", linux_fs_name((unsigned long)sfs.f_type));
        } else {
            snprintf(out->fs_type, sizeof(out->fs_type), "unknown");
        }
    }

    struct stat st_donor;
    struct stat st_dest;
    if (stat(donor_dir, &st_donor) != 0 || stat(dest_parent_dir, &st_dest) != 0) {
        snprintf(out->detail, sizeof(out->detail), "stat failed");
        return SOURCE_OK;
    }
    if (st_donor.st_dev != st_dest.st_dev) {
        snprintf(out->detail, sizeof(out->detail), "cross-device (EXDEV)");
        return SOURCE_OK;
    }

    char src_tmp[SOURCE_PATH_MAX];
    char dst_tmp[SOURCE_PATH_MAX];
    long pid = (long)getpid();
    int n1 = snprintf(src_tmp, sizeof(src_tmp), "%s/.source-probe-src-%ld", donor_dir, pid);
    int n2 = snprintf(dst_tmp, sizeof(dst_tmp), "%s/.source-probe-dst-%ld", dest_parent_dir, pid);
    if (n1 < 0 || (size_t)n1 >= sizeof(src_tmp) || n2 < 0 || (size_t)n2 >= sizeof(dst_tmp)) {
        return SOURCE_ERR_FORMAT;
    }
    int sfd = open(src_tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (sfd < 0) {
        snprintf(out->detail, sizeof(out->detail), "cannot create probe file in donor");
        return SOURCE_OK;
    }
    uint8_t block[16384];
    memset(block, 0x5a, sizeof(block));
    if (source_write_all(sfd, block, sizeof(block)) != SOURCE_OK) {
        close(sfd);
        unlink(src_tmp);
        return SOURCE_OK;
    }
    int dfd = open(dst_tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        unlink(src_tmp);
        snprintf(out->detail, sizeof(out->detail), "cannot create probe file in destination");
        return SOURCE_OK;
    }
    int irc = ioctl(dfd, FICLONE, sfd);
    int saved_err = errno;
    if (irc == 0) {
        out->supported = true;
        out->extent_shared_verified = diagnostics && probe_fiemap_shared(dfd);
        snprintf(out->detail, sizeof(out->detail), "FICLONE supported");
    } else {
        out->supported = false;
        bool unsupported = saved_err == EOPNOTSUPP || saved_err == ENOSYS ||
                           saved_err == EINVAL || saved_err == EXDEV;
        snprintf(out->detail, sizeof(out->detail),
                 unsupported ? "FICLONE unsupported: %s" : "FICLONE failed: %s",
                 strerror(saved_err));
    }
    close(dfd);
    close(sfd);
    unlink(dst_tmp);
    unlink(src_tmp);
    return SOURCE_OK;
}

int source_cow_probe(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out) {
    return probe_linux(donor_dir, dest_parent_dir, true, out);
}

int source_cow_probe_add(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out) {
    return probe_linux(donor_dir, dest_parent_dir, false, out);
}

static int clone_regular_at(int src_parent, const char *src_path, int dst_parent, const char *dst_path, const mode_t *mode) {
    int sfd = openat(src_parent, src_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (sfd < 0) {
        return SOURCE_ERR_IO;
    }
    struct stat st;
    if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(sfd);
        return SOURCE_ERR_IO;
    }
    int dfd = openat(dst_parent, dst_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                     mode != NULL ? *mode : st.st_mode & 0777u);
    if (dfd < 0) {
        close(sfd);
        return SOURCE_ERR_IO;
    }
    int rc = SOURCE_OK;
    if (st.st_size > 0 && ioctl(dfd, FICLONE, sfd) != 0) {
        rc = copy_fd_all(sfd, dfd, st.st_size);
    }
    close(dfd);
    close(sfd);
    if (rc != SOURCE_OK) {
        unlinkat(dst_parent, dst_path, 0);
    }
    return rc;
}

int source_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode) {
    return clone_regular_at(AT_FDCWD, src_path, AT_FDCWD, dst_path, &mode);
}

static int clone_tree_rec(int src_parent, const char *src_name, int dst_parent, const char *dst_name, size_t depth) {
    if (depth >= 256) {
        return SOURCE_ERR_FORMAT;
    }
    struct stat st;
    if (fstatat(src_parent, src_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return SOURCE_ERR_IO;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[SOURCE_PATH_MAX];
        ssize_t n = readlinkat(src_parent, src_name, target, sizeof(target));
        if (n < 0 || (size_t)n >= sizeof(target)) {
            return SOURCE_ERR_IO;
        }
        target[n] = '\0';
        return symlinkat(target, dst_parent, dst_name) == 0 ? SOURCE_OK : SOURCE_ERR_IO;
    }
    if (S_ISREG(st.st_mode)) {
        return clone_regular_at(src_parent, src_name, dst_parent, dst_name, NULL);
    }
    if (!S_ISDIR(st.st_mode)) {
        return SOURCE_OK;
    }
    if (mkdirat(dst_parent, dst_name, st.st_mode & 0777u) != 0 && errno != EEXIST) {
        return SOURCE_ERR_IO;
    }
    DIR *d = source_opendir_at(src_parent, src_name);
    if (d == NULL) {
        return SOURCE_ERR_IO;
    }
    int ddir = openat(dst_parent, dst_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (ddir < 0) {
        closedir(d);
        return SOURCE_ERR_IO;
    }
    struct dirent *ent;
    int rc = SOURCE_OK;
    while ((ent = readdir(d)) != NULL) {
        if (source_is_dot_dir(ent->d_name)) {
            continue;
        }
        rc = clone_tree_rec(dirfd(d), ent->d_name, ddir, ent->d_name, depth + 1);
        if (rc != SOURCE_OK) {
            break;
        }
    }
    closedir(d);
    close(ddir);
    return rc;
}

int source_cow_clone_tree_simple(const char *src_path, const char *dst_path) {
    char dst_parent[SOURCE_PATH_MAX];
    if (source_path_dirname(dst_path, dst_parent, sizeof(dst_parent)) == SOURCE_OK) {
        (void)source_mkdir_p(dst_parent, 0777);
    }
    return clone_tree_rec(AT_FDCWD, src_path, AT_FDCWD, dst_path, 0);
}

#define DIRFD_LRU_SLOTS 64

typedef struct {
    const char *path;
    size_t len;
    int root_id;
    int fd;
    uint64_t stamp;
} dirfd_slot;

typedef struct {
    dirfd_slot slots[DIRFD_LRU_SLOTS];
    int cap;
    uint64_t clock;
    bool use_openat2;
} dirfd_lru;

static void dirfd_lru_init(dirfd_lru *c, int cap) {
    memset(c, 0, sizeof(*c));
    c->cap = cap;
    for (int i = 0; i < cap; i++) {
        c->slots[i].fd = -1;
    }
    c->use_openat2 = true;
}

static void dirfd_lru_free(dirfd_lru *c) {
    for (int i = 0; i < c->cap; i++) {
        if (c->slots[i].fd >= 0) {
            close(c->slots[i].fd);
            c->slots[i].fd = -1;
        }
    }
}

static int dirfd_lru_get(dirfd_lru *c, int root_id, int root_fd, const char *rel_dir, size_t dir_len) {
    if (dir_len == 0) {
        return root_fd;
    }
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < c->cap; i++) {
        dirfd_slot *s = &c->slots[i];
        if (s->fd < 0) {
            victim = i;
            break;
        }
        if (s->root_id == root_id && s->len == dir_len && memcmp(s->path, rel_dir, dir_len) == 0) {
            s->stamp = ++c->clock;
            return s->fd;
        }
        if (s->stamp < oldest) {
            oldest = s->stamp;
            victim = i;
        }
    }
    char dir_z[SOURCE_PATH_MAX];
    if (dir_len >= sizeof(dir_z)) {
        return -1;
    }
    memcpy(dir_z, rel_dir, dir_len);
    dir_z[dir_len] = '\0';
    int fd = open_beneath_dir(root_fd, dir_z, &c->use_openat2);
    if (fd < 0) {
        return -1;
    }
    if (c->slots[victim].fd >= 0) {
        close(c->slots[victim].fd);
    }
    c->slots[victim].root_id = root_id;
    c->slots[victim].path = rel_dir;
    c->slots[victim].len = dir_len;
    c->slots[victim].fd = fd;
    c->slots[victim].stamp = ++c->clock;
    return fd;
}

typedef struct {
    char *path;
    size_t len;
    int depth;
} dir_item;

static int dir_item_cmp(const void *va, const void *vb) {
    const dir_item *a = (const dir_item *)va;
    const dir_item *b = (const dir_item *)vb;
    if (a->depth != b->depth) {
        return a->depth < b->depth ? -1 : 1;
    }
    return source_plan_sort_cmp_paths(a->path, a->len, b->path, b->len);
}

typedef struct {
    int dst_root_fd;
    int lru_cap;
    const dir_item *dirs;
    size_t end;
    size_t next_idx;
    int err;
} mkdir_level_ctx;

static void *mkdir_worker(void *arg) {
    mkdir_level_ctx *ctx = (mkdir_level_ctx *)arg;
    dirfd_lru lru;
    dirfd_lru_init(&lru, ctx->lru_cap);
    for (;;) {
        size_t i = __atomic_fetch_add(&ctx->next_idx, 1, __ATOMIC_RELAXED);
        if (i >= ctx->end) {
            break;
        }
        const dir_item *di = &ctx->dirs[i];
        const char *slash = NULL;
        for (size_t k = di->len; k > 0; k--) {
            if (di->path[k - 1] == '/') {
                slash = di->path + k - 1;
                break;
            }
        }
        int pfd = ctx->dst_root_fd;
        const char *base = di->path;
        if (slash != NULL) {
            size_t plen = (size_t)(slash - di->path);
            pfd = dirfd_lru_get(&lru, 0, ctx->dst_root_fd, di->path, plen);
            base = slash + 1;
        }
        if (pfd < 0 || (mkdirat(pfd, base, 0777) != 0 && errno != EEXIST)) {
            __atomic_store_n(&ctx->err, SOURCE_ERR_IO, __ATOMIC_RELEASE);
            break;
        }
    }
    dirfd_lru_free(&lru);
    return NULL;
}

static int create_dirs_bfs(int dst_root_fd, const source_plan *plan, int nthreads, int lru_cap) {
    size_t cap = 0;
    size_t cnt = 0;
    dir_item *items = NULL;
    source_arena arena = {.default_block_size = 65536};

    const char *last_dir = NULL;
    size_t last_dir_len = 0;

    for (size_t i = 0; i < plan->count; i++) {
        const source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_SKIP_SPARSE) {
            continue;
        }
        size_t target_dlen = te->action == SOURCE_ACT_GITLINK ? te->path_len : te->dir_len;
        if (target_dlen == 0) {
            continue;
        }
        if (last_dir != NULL && last_dir_len == target_dlen && memcmp(last_dir, te->path, target_dlen) == 0) {
            continue;
        }
        last_dir = te->path;
        last_dir_len = target_dlen;

        int depth = 0;
        size_t pos = 0;
        while (pos < target_dlen) {
            while (pos < target_dlen && te->path[pos] != '/') {
                pos++;
            }
            if (!source_vec_grow((void **)&items, &cap, cnt + 1, sizeof(*items), 256)) {
                free(items);
                source_arena_free(&arena);
                return SOURCE_ERR_NOMEM;
            }
            char *s = source_arena_strndup(&arena, te->path, pos);
            if (s == NULL) {
                free(items);
                source_arena_free(&arena);
                return SOURCE_ERR_NOMEM;
            }
            items[cnt++] = (dir_item){s, pos, ++depth};
            if (pos < target_dlen) {
                pos++;
            }
        }
    }

    if (cnt == 0) {
        free(items);
        source_arena_free(&arena);
        return SOURCE_OK;
    }

    qsort(items, cnt, sizeof(dir_item), dir_item_cmp);
    size_t uniq = 0;
    for (size_t i = 0; i < cnt; i++) {
        if (uniq == 0 || items[i].len != items[uniq - 1].len ||
            memcmp(items[i].path, items[uniq - 1].path, items[i].len) != 0) {
            items[uniq++] = items[i];
        }
    }

    int rc = SOURCE_OK;
    size_t idx = 0;
    while (idx < uniq && rc == SOURCE_OK) {
        int depth = items[idx].depth;
        size_t end = idx + 1;
        while (end < uniq && items[end].depth == depth) {
            end++;
        }
        size_t level_n = end - idx;
        mkdir_level_ctx mctx;
        mctx.dst_root_fd = dst_root_fd;
        mctx.lru_cap = lru_cap;
        mctx.dirs = items;
        mctx.end = end;
        mctx.next_idx = idx;
        mctx.err = SOURCE_OK;
        if (level_n < 48 || nthreads <= 1) {
            mkdir_worker(&mctx);
        } else {
            int nw = nthreads;
            if ((size_t)nw > level_n / 16) {
                nw = (int)(level_n / 16);
            }
            pthread_t th[16];
            int started = 0;
            while (started < nw - 1 &&
                   pthread_create(&th[started], NULL, mkdir_worker, &mctx) == 0) {
                started++;
            }
            mkdir_worker(&mctx);
            for (int t = 0; t < started; t++) {
                pthread_join(th[t], NULL);
            }
        }
        rc = mctx.err;
        idx = end;
    }

    free(items);
    source_arena_free(&arena);
    return rc;
}

typedef struct {
    size_t start;
    size_t end;
} work_chunk;

typedef struct {
    const source_config *cfg;
    const source_add_opts *opts;
    source_odb *odb;
    size_t donor_count;
    int *donor_root_fds;
    int dst_root_fd;
    int lru_cap;
    source_plan *plan;
    const size_t *dedup_master;
    const work_chunk *chunks;
    size_t chunk_count;
    size_t next_chunk;
    volatile sig_atomic_t *cancel_flag;
    int err;
} linux_pool_ctx;

typedef struct {
    linux_pool_ctx *pool;
    source_stats local_stats;
} linux_worker_arg;

static bool stat_same_toctou(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static int materialize_blob_at(source_odb *odb, int dst_dirfd, const char *base, source_target_entry *te, source_stats *st) {
    int rc = write_odb_entry_at(odb, dst_dirfd, base, te, false);
    if (rc == SOURCE_OK) {
        te->materialized = true;
        st->materialized_files++;
    }
    return rc;
}

static int verify_cloned_fd(int fd, uint64_t size, source_hash_alg alg, const source_oid *want_oid) {
    if (lseek(fd, 0, SEEK_SET) != 0) {
        return SOURCE_ERR_IO;
    }
    source_oid got;
    int rc = source_hash_file_as_blob(alg, fd, size, true, &got);
    if (rc != SOURCE_OK) {
        return rc;
    }
    return source_oid_eq(&got, want_oid) ? SOURCE_OK : SOURCE_ERR_FORMAT;
}

static int materialize_symlink_at(
    const source_config *cfg,
    source_odb *odb,
    int dst_dirfd,
    const char *base,
    source_target_entry *te,
    source_stats *st
) {
    int rc = write_odb_entry_at(odb, dst_dirfd, base, te, cfg->symlinks);
    if (rc == SOURCE_OK) {
        st->symlink_files++;
    }
    return rc;
}

static int process_linux_entry(
    linux_pool_ctx *pool,
    dirfd_lru *lru,
    source_target_entry *te,
    source_stats *st
) {
    const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
    int dst_dirfd = dirfd_lru_get(lru, 0, pool->dst_root_fd, te->path, te->dir_len);
    if (dst_dirfd < 0) {
        return SOURCE_ERR_IO;
    }

    if (te->action == SOURCE_ACT_GITLINK) {
        if (fstatat(dst_dirfd, base, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
            te->out_stat.st_size = 0;
            te->has_stat = true;
        }
        st->gitlink_entries++;
        return SOURCE_OK;
    }

    if (te->action == SOURCE_ACT_SYMLINK) {
        return materialize_symlink_at(pool->cfg, pool->odb, dst_dirfd, base, te, st);
    }

    if (te->action == SOURCE_ACT_CLONE_PATH || te->action == SOURCE_ACT_CLONE_OID) {
        const source_index_entry *de = te->donor_entry;
        mode_t mode = te->mode == 0100755u ? 0777 : 0666;
        if (de != NULL && de->file_size == 0 && source_oid_is_empty_blob(&te->oid)) {
            int dfd = openat(dst_dirfd, base, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
            if (dfd < 0) {
                return SOURCE_ERR_IO;
            }
            if (fstat(dfd, &te->out_stat) == 0) {
                te->has_stat = true;
            }
            close(dfd);
            st->zero_byte_files++;
            return SOURCE_OK;
        }
        if (de != NULL && te->donor_wt_idx < pool->donor_count && pool->donor_root_fds[te->donor_wt_idx] >= 0 &&
            source_path_is_safe(de->path, de->path_len)) {
            size_t d_dirlen = 0;
            for (size_t k = de->path_len; k > 0; k--) {
                if (de->path[k - 1] == '/') {
                    d_dirlen = k - 1;
                    break;
                }
            }
            const char *sbase = d_dirlen > 0 ? de->path + d_dirlen + 1 : de->path;
            int sdirfd = dirfd_lru_get(lru, (int)(te->donor_wt_idx + 1), pool->donor_root_fds[te->donor_wt_idx], de->path, d_dirlen);
            if (sdirfd >= 0) {
                int sfd = openat(sdirfd, sbase, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                if (sfd >= 0) {
                    struct stat st_before;
                    if (fstat(sfd, &st_before) == 0 &&
                        source_index_entry_matches_stat(de, &st_before, pool->cfg->trust_ctime, pool->cfg->file_mode)) {
                        bool verify = pool->opts->verify_mode == SOURCE_VERIFY_HASH || te->verify_donor;
                        int dflags = (verify ? O_RDWR : O_WRONLY) |
                                     O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
                        int dfd = openat(dst_dirfd, base, dflags, mode);
                        if (dfd >= 0) {
                            bool cloned_ok = false;
                            if (ioctl(dfd, FICLONE, sfd) == 0) {
                                cloned_ok = true;
                            } else if ((errno == EOPNOTSUPP || errno == EINVAL) &&
                                       (st_before.st_size <= 16384 || allow_copy_fallback_env())) {
                                if (copy_fd_all(sfd, dfd, st_before.st_size) == SOURCE_OK) {
                                    cloned_ok = true;
                                }
                            }
                            if (cloned_ok) {
                                struct stat st_after;
                                if (fstat(sfd, &st_after) == 0 && stat_same_toctou(&st_before, &st_after)) {
                                    bool hash_ok = true;
                                    if (verify) {
                                        hash_ok = verify_cloned_fd(dfd, (uint64_t)st_before.st_size, pool->cfg->hash_alg, &te->oid) == SOURCE_OK;
                                    }
                                    if (hash_ok) {
                                        struct timespec ts[2];
                                        ts[0] = st_before.st_atim;
                                        ts[1] = st_before.st_mtim;
                                        (void)futimens(dfd, ts);
                                    }
                                    if (hash_ok && fstat(dfd, &te->out_stat) == 0) {
                                        te->has_stat = true;
                                        close(dfd);
                                        close(sfd);
                                        st->cloned_files++;
                                        if (te->action == SOURCE_ACT_CLONE_OID) {
                                            st->oid_donor_matches++;
                                        }
                                        return SOURCE_OK;
                                    }
                                }
                            }
                            close(dfd);
                            unlinkat(dst_dirfd, base, 0);
                        }
                    }
                    close(sfd);
                }
            }
        }
    }

    return materialize_blob_at(pool->odb, dst_dirfd, base, te, st);
}

static void *linux_pool_worker(void *arg) {
    linux_worker_arg *wa = (linux_worker_arg *)arg;
    linux_pool_ctx *pool = wa->pool;
    dirfd_lru lru;
    dirfd_lru_init(&lru, pool->lru_cap);

    for (;;) {
        if (pool->cancel_flag != NULL && *pool->cancel_flag != 0) {
            __atomic_store_n(&pool->err, SOURCE_ERR_SIGNAL, __ATOMIC_RELEASE);
            break;
        }
        if (__atomic_load_n(&pool->err, __ATOMIC_ACQUIRE) != SOURCE_OK) {
            break;
        }
        size_t ci = __atomic_fetch_add(&pool->next_chunk, 1, __ATOMIC_RELAXED);
        if (ci >= pool->chunk_count) {
            break;
        }
        const work_chunk *ch = &pool->chunks[ci];
        for (size_t i = ch->start; i < ch->end; i++) {
            source_target_entry *te = &pool->plan->entries[i];
            if (te->action == SOURCE_ACT_SKIP_SPARSE) {
                wa->local_stats.skipped_sparse_files++;
                continue;
            }
            if (te->action == SOURCE_ACT_ATTR_CHECKOUT) {
                wa->local_stats.attr_fallback_files++;
                continue;
            }
            if (te->case_collision) {
                continue;
            }
            if (pool->dedup_master != NULL && pool->dedup_master[i] != SIZE_MAX) {
                continue;
            }
            int rc = process_linux_entry(pool, &lru, te, &wa->local_stats);
            if (rc != SOURCE_OK) {
                __atomic_store_n(&pool->err, rc, __ATOMIC_RELEASE);
                break;
            }
        }
    }

    dirfd_lru_free(&lru);
    return NULL;
}

static int build_dedup_masters(const source_plan *plan, size_t **out, size_t *dedup_count_out) {
    *out = NULL;
    *dedup_count_out = 0;
    size_t mat_count = 0;
    for (size_t i = 0; i < plan->count; i++) {
        if (plan->entries[i].action == SOURCE_ACT_MATERIALIZE && !plan->entries[i].case_collision) {
            mat_count++;
        }
    }
    if (mat_count < 2) {
        return SOURCE_OK;
    }
    size_t cap = 128;
    while (cap < mat_count * 2) {
        cap *= 2;
    }
    size_t *masters = malloc(plan->count * sizeof(*masters));
    size_t *tab = calloc(cap, sizeof(*tab));
    if (masters == NULL || tab == NULL) {
        free(masters);
        free(tab);
        return SOURCE_ERR_NOMEM;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        const source_target_entry *te = &plan->entries[i];
        masters[i] = SIZE_MAX;
        if (te->action == SOURCE_ACT_MATERIALIZE && !te->case_collision) {
            masters[i] = dedup_source(plan, i, tab, mask);
            *dedup_count_out += masters[i] != SIZE_MAX;
        }
    }
    free(tab);
    *out = masters;
    return SOURCE_OK;
}

int source_cow_materialize(
    const source_config *cfg,
    const source_add_opts *opts,
    source_odb *odb,
    const source_donor_wt *donors,
    size_t donor_count,
    const char *dest_root,
    source_plan *plan,
    source_stats *stats,
    volatile sig_atomic_t *cancel_flag
) {
    if (donor_count > MAX_DONORS) {
        return SOURCE_ERR_FORMAT;
    }
    if (plan->has_case_collisions) {
        for (size_t i = 0; i < plan->count; i++) {
            const source_target_entry *te = &plan->entries[i];
            if (te->case_collision && te->action == SOURCE_ACT_ATTR_CHECKOUT) {
                return SOURCE_ERR_FALLBACK;
            }
        }
    }

    int dst_root_fd = open(dest_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dst_root_fd < 0) {
        return SOURCE_ERR_IO;
    }

    int nthreads = source_cpu_count() * 2;
    if (nthreads < 4) {
        nthreads = 4;
    }
    if (nthreads > 16) {
        nthreads = 16;
    }

    int lru_cap = DIRFD_LRU_SLOTS;
    int single_lru_cap = DIRFD_LRU_SLOTS;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        long cur = (long)rl.rlim_cur;
        long avail = cur - (32 + (long)donor_count);
        if (avail < 8) {
            nthreads = 1;
            lru_cap = 2;
            single_lru_cap = 2;
        } else {
            if ((long)nthreads * 6 > avail) {
                nthreads = (int)(avail / 6);
            }
            long per_thread = (avail - (long)nthreads * 2) / (long)nthreads;
            if (per_thread > DIRFD_LRU_SLOTS) {
                per_thread = DIRFD_LRU_SLOTS;
            }
            lru_cap = (int)per_thread;
            long single = avail - 4;
            if (single > DIRFD_LRU_SLOTS) {
                single = DIRFD_LRU_SLOTS;
            }
            single_lru_cap = (int)single;
        }
    }

    int rc = create_dirs_bfs(dst_root_fd, plan, nthreads, lru_cap);
    if (rc != SOURCE_OK) {
        close(dst_root_fd);
        return rc;
    }

    size_t dedup_count;
    size_t *dedup_master;
    rc = build_dedup_masters(plan, &dedup_master, &dedup_count);
    if (rc != SOURCE_OK) {
        close(dst_root_fd);
        return rc;
    }

    int donor_root_fds[MAX_DONORS];
    open_donor_roots(donors, donor_count, donor_root_fds);

    size_t chunk_cap = 0;
    size_t chunk_cnt = 0;
    work_chunk *chunks = NULL;
    size_t idx = 0;
    while (idx < plan->count) {
        size_t start = idx;
        uint32_t dlen = plan->entries[start].dir_len;
        const char *dpath = plan->entries[start].path;
        idx++;
        while (idx < plan->count && (idx - start) < 128 &&
               plan->entries[idx].dir_len == dlen &&
               (dlen == 0 || memcmp(plan->entries[idx].path, dpath, dlen) == 0)) {
            idx++;
        }
        if (!source_vec_grow((void **)&chunks, &chunk_cap, chunk_cnt + 1, sizeof(*chunks), 256)) {
            rc = SOURCE_ERR_NOMEM;
            break;
        }
        chunks[chunk_cnt++] = (work_chunk){start, idx};
    }

    if (rc == SOURCE_OK && chunk_cnt > 0) {
        linux_pool_ctx pool;
        memset(&pool, 0, sizeof(pool));
        pool.cfg = cfg;
        pool.opts = opts;
        pool.odb = odb;
        pool.donor_count = donor_count;
        pool.donor_root_fds = donor_root_fds;
        pool.dst_root_fd = dst_root_fd;
        pool.lru_cap = lru_cap;
        pool.plan = plan;
        pool.dedup_master = dedup_master;
        pool.chunks = chunks;
        pool.chunk_count = chunk_cnt;
        pool.next_chunk = 0;
        pool.cancel_flag = cancel_flag;
        pool.err = SOURCE_OK;

        int nw = nthreads;
        if ((size_t)nw > chunk_cnt) {
            nw = (int)chunk_cnt;
        }
        linux_worker_arg wargs[16];
        pthread_t th[16];
        memset(wargs, 0, sizeof(wargs));
        for (int t = 0; t < nw; t++) {
            wargs[t].pool = &pool;
        }
        int started = 0;
        while (started < nw - 1 &&
               pthread_create(&th[started], NULL, linux_pool_worker, &wargs[started]) == 0) {
            started++;
        }
        linux_pool_worker(&wargs[started]);
        for (int t = 0; t < started; t++) {
            pthread_join(th[t], NULL);
        }
        for (int t = 0; t < nw; t++) {
            stats->cloned_files += wargs[t].local_stats.cloned_files;
            stats->oid_donor_matches += wargs[t].local_stats.oid_donor_matches;
            stats->materialized_files += wargs[t].local_stats.materialized_files;
            stats->symlink_files += wargs[t].local_stats.symlink_files;
            stats->gitlink_entries += wargs[t].local_stats.gitlink_entries;
            stats->attr_fallback_files += wargs[t].local_stats.attr_fallback_files;
            stats->zero_byte_files += wargs[t].local_stats.zero_byte_files;
            stats->skipped_sparse_files += wargs[t].local_stats.skipped_sparse_files;
        }
        rc = pool.err;
    }

    if (rc == SOURCE_OK && dedup_count > 0) {
        dirfd_lru lru;
        dirfd_lru_init(&lru, single_lru_cap);
        for (size_t i = 0; i < plan->count; i++) {
            if (dedup_master[i] == SIZE_MAX) {
                continue;
            }
            source_target_entry *te = &plan->entries[i];
            const source_target_entry *me = &plan->entries[dedup_master[i]];
            const char *mbase = me->dir_len > 0 ? me->path + me->dir_len + 1 : me->path;
            const char *tbase = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
            int mdir = dirfd_lru_get(&lru, 0, dst_root_fd, me->path, me->dir_len);
            int tdir = dirfd_lru_get(&lru, 0, dst_root_fd, te->path, te->dir_len);
            bool ok = false;
            if (mdir >= 0 && tdir >= 0) {
                int sfd = openat(mdir, mbase, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (sfd >= 0) {
                    mode_t mode = te->mode == 0100755u ? 0777 : 0666;
                    int dfd = openat(tdir, tbase, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
                    if (dfd >= 0) {
                        if ((me->has_stat && me->out_stat.st_size == 0 && source_oid_is_empty_blob(&te->oid)) || ioctl(dfd, FICLONE, sfd) == 0 ||
                            (me->has_stat && allow_copy_fallback_env() && copy_fd_all(sfd, dfd, me->out_stat.st_size) == SOURCE_OK)) {
                            if (fstat(dfd, &te->out_stat) == 0) {
                                te->has_stat = true;
                                ok = true;
                                stats->dedup_cloned_files++;
                            }
                        }
                        close(dfd);
                        if (!ok) {
                            unlinkat(tdir, tbase, 0);
                        }
                    }
                    close(sfd);
                }
            }
            if (!ok) {
                if (tdir < 0 || materialize_blob_at(odb, tdir, tbase, te, stats) != SOURCE_OK) {
                    rc = SOURCE_ERR_IO;
                    break;
                }
            }
        }
        dirfd_lru_free(&lru);
    }

    if (rc == SOURCE_OK && plan->has_case_collisions) {
        dirfd_lru lru;
        dirfd_lru_init(&lru, single_lru_cap);
        for (size_t i = 0; i < plan->count; i++) {
            source_target_entry *te = &plan->entries[i];
            if (!te->case_collision || te->action == SOURCE_ACT_SKIP_SPARSE || te->action == SOURCE_ACT_ATTR_CHECKOUT) {
                continue;
            }
            const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
            int tdir = dirfd_lru_get(&lru, 0, dst_root_fd, te->path, te->dir_len);
            if (tdir < 0) {
                rc = SOURCE_ERR_IO;
                break;
            }
            if (te->action == SOURCE_ACT_GITLINK) {
                if (mkdirat(tdir, base, 0777) != 0 && errno != EEXIST) {
                    (void)unlinkat(tdir, base, 0);
                    if (mkdirat(tdir, base, 0777) != 0 && errno != EEXIST) {
                        rc = SOURCE_ERR_IO;
                        break;
                    }
                }
                if (fstatat(tdir, base, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
                    te->out_stat.st_size = 0;
                    te->has_stat = true;
                }
                stats->gitlink_entries++;
            } else if (te->action == SOURCE_ACT_SYMLINK) {
                (void)unlinkat(tdir, base, 0);
                rc = materialize_symlink_at(cfg, odb, tdir, base, te, stats);
                if (rc != SOURCE_OK) {
                    break;
                }
            } else {
                (void)unlinkat(tdir, base, 0);
                rc = materialize_blob_at(odb, tdir, base, te, stats);
                if (rc != SOURCE_OK) {
                    break;
                }
            }
        }
        dirfd_lru_free(&lru);
    }

    free(chunks);
    free(dedup_master);
    close_donor_roots(donor_root_fds, donor_count);
    close(dst_root_fd);
    return rc;
}

#else
typedef int source_cow_linux_unused;
#endif
