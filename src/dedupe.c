#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "dedupe.h"
#include "config.h"
#include "cow.h"
#include "index.h"
#include "odb.h"
#include "util.h"
#include "worktree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#elif defined(__APPLE__)
#include <sys/acl.h>
#include <sys/clonefile.h>
#endif

#if defined(__clang__)
#define SOURCE_DEDUPE_COLD __attribute__((cold, minsize))
#define SOURCE_DEDUPE_NOINLINE __attribute__((cold, minsize, noinline))
#else
#define SOURCE_DEDUPE_COLD __attribute__((cold))
#define SOURCE_DEDUPE_NOINLINE __attribute__((cold, noinline))
#endif

#define DEDUPE_CMP_BUFSZ 65536u
#define EXT_FLAG_SHARED 1u
#define EXT_FLAG_ENCODED 2u
#if defined(__linux__)
#define DEDUPE_CHUNK_MAX (16ULL * 1024ULL * 1024ULL)
#endif
#if defined(__APPLE__)
#define DEDUPE_APFS_CLEAR_FLAGS (UF_IMMUTABLE | UF_APPEND | UF_NODUMP | UF_HIDDEN | UF_OPAQUE)
#define DEDUPE_STAT_MTIME(st) ((st)->st_mtimespec)
#define DEDUPE_STAT_CTIME(st) ((st)->st_ctimespec)
#else
#define DEDUPE_STAT_MTIME(st) ((st)->st_mtim)
#define DEDUPE_STAT_CTIME(st) ((st)->st_ctim)
#endif

typedef struct {
    char *root_dir;
    char *git_dir;
    char *index_path;
    char fs_type[32];
    dev_t root_dev;
    int root_fd;
    bool trust_ctime;
    bool cow_ok;
    bool probe_reliable;
    bool loaded;
    bool index_dirty;
    source_index index;
} dedupe_wt;

typedef struct {
    dev_t dev;
    ino_t ino;
    uint64_t size;
    uint64_t alloc_bytes;
    const source_oid *oid;
    uint32_t wt_idx;
    uint32_t entry_idx;
    struct timespec mtime;
    struct timespec ctime;
#if defined(__linux__)
    bool read_only;
#endif
} dedupe_file;

typedef struct {
    size_t file_idx;
    uint64_t unshared_bytes;
#if defined(__linux__)
    uint64_t gained;
#endif
    bool mapped;
    bool ok;
} cluster_member;

typedef struct {
    uint64_t phys;
    uint64_t len;
#if defined(__linux__)
    uint8_t flags;
#endif
    bool is_hole;
} extent_info;

typedef struct {
    uint64_t phys;
    uint64_t len;
    uint32_t owner;
#if defined(__linux__)
    uint8_t flags;
#endif
} extent_span;

typedef struct {
    extent_span *items;
    size_t count;
    size_t cap;
} span_vec;

typedef struct {
    uint64_t pos;
    int tag;
} span_ev;

typedef struct {
    union {
        struct {
            bool large_odb_open;
            dedupe_wt *wts;
            size_t wt_count;
            size_t wt_cap;
            dedupe_file *files;
            size_t file_count;
            size_t file_cap;
            source_buf ob;
            source_cow_probe_result probe;
            source_config base_cfg;
            source_repo repo;
        };
        char hdr_pad[7 * SOURCE_PATH_MAX];
    };
    char index_override[SOURCE_PATH_MAX];
    char scratch[2][SOURCE_PATH_MAX];
    source_odb large_odb;
} dedupe_run_state;

_Static_assert(offsetof(dedupe_run_state, index_override) == 7 * SOURCE_PATH_MAX, "dedupe_run_state path slots not 4K aligned");

static SOURCE_DEDUPE_NOINLINE void close_fd_pair(int fd, int dirfd, int root_fd) {
    if (fd >= 0) {
        close(fd);
    }
    if (dirfd >= 0 && dirfd != root_fd) {
        close(dirfd);
    }
}

static SOURCE_DEDUPE_NOINLINE void free_dedupe_wt(dedupe_wt *w) {
    if (w->loaded) {
        source_index_free(&w->index);
    }
    if (w->root_fd >= 0) {
        close(w->root_fd);
    }
    free(w->root_dir);
    free(w->git_dir);
    free(w->index_path);
}

static SOURCE_DEDUPE_COLD bool is_dirty_open_err(int err) {
    return err == ENOENT || err == ENOTDIR || err == ELOOP;
}

static SOURCE_DEDUPE_NOINLINE void record_skip(source_dedupe_report *rep, bool dirty) {
    if (dirty) {
        rep->skipped_dirty++;
    } else {
        rep->skipped_other++;
    }
}

static SOURCE_DEDUPE_NOINLINE void set_wt_probe(dedupe_wt *w, bool cow_ok, bool reliable, const char *fs_type) {
    w->cow_ok = cow_ok;
    w->probe_reliable = reliable;
    source_copy_cstr(w->fs_type, sizeof(w->fs_type), fs_type);
}

static SOURCE_DEDUPE_NOINLINE bool resolve_path_from(const char *base_dir, const char *p, bool require_real, char out[SOURCE_PATH_MAX]) {
    if (p == NULL || p[0] == '\0' ||
        !source_path_join_rel((base_dir != NULL && base_dir[0] != '\0') ? base_dir : ".", p, out, SOURCE_PATH_MAX)) {
        out[0] = '\0';
        return false;
    }
    if (source_path_realpath(out, out, SOURCE_PATH_MAX) == SOURCE_OK) {
        return true;
    }
    const char *slash = require_real ? NULL : strrchr(out, '/');
    char *leaf = slash != NULL ? strdup(slash + 1) : NULL;
    bool ok = leaf != NULL &&
              source_path_dirname(out, out, SOURCE_PATH_MAX) == SOURCE_OK &&
              source_path_realpath(out, out, SOURCE_PATH_MAX) == SOURCE_OK &&
              source_path_join(out, SOURCE_PATH_MAX, out, leaf) == SOURCE_OK;
    free(leaf);
    if (!ok) {
        out[0] = '\0';
    }
    return ok;
}

static SOURCE_DEDUPE_NOINLINE size_t run_git_split(
    dedupe_run_state *rs,
    const char *cwd,
    const char *const *argv,
    const char **lines_out,
    size_t max_lines,
    int *rc_out
) {
    source_buf *buf = &rs->ob;
    source_buf_reset(buf);
    int rc = source_run_git_capture(cwd, argv, true, buf);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    if (rc != 0) {
        return 0;
    }
    size_t n = 0;
    size_t pos = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (n < max_lines && source_next_line((const uint8_t *)buf->data, buf->len, &pos, &lp, &l)) {
        char *s = buf->data + (size_t)(lp - (const uint8_t *)buf->data);
        s[l] = '\0';
        lines_out[n++] = s;
    }
    return n;
}

static SOURCE_DEDUPE_NOINLINE bool run_git_resolve_one(
    dedupe_run_state *rs,
    const char *cwd,
    const char *const *argv,
    const char *fallback,
    bool require_real,
    char out[SOURCE_PATH_MAX]
) {
    const char *line = NULL;
    const char *val = run_git_split(rs, cwd, argv, &line, 1, NULL) >= 1 && line[0] != '\0' ? line : fallback;
    return resolve_path_from(cwd, val, require_real, out);
}

static SOURCE_DEDUPE_NOINLINE int add_wt_unique(
    dedupe_run_state *rs,
    const char *root_dir,
    const char *git_dir,
    const char *index_override
) {
    char *real_root = realpath(root_dir, NULL);
    if (real_root == NULL) {
        return 0;
    }
    int rc = 0;
    int rfd = -1;
    for (size_t i = 0; i < rs->wt_count; i++) {
        if (strcmp(rs->wts[i].root_dir, real_root) == 0) {
            rc = 1;
            goto done;
        }
    }
    rfd = open(real_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (rfd < 0 || fstat(rfd, &st) != 0) {
        goto done;
    }
    if (!source_vec_grow((void **)&rs->wts, &rs->wt_cap, rs->wt_count + 1, sizeof(dedupe_wt), 8)) {
        rc = -1;
        goto done;
    }
    dedupe_wt *w = &rs->wts[rs->wt_count];
    memset(w, 0, sizeof(*w));
    w->root_dev = st.st_dev;
    w->root_fd = rfd;
    w->root_dir = real_root;
    w->git_dir = strdup(git_dir);
    w->index_path = index_override != NULL ? strdup(index_override) : source_path_join_alloc(git_dir, "index");
    if (w->git_dir == NULL || w->index_path == NULL) {
        free_dedupe_wt(w);
        return -1;
    }
    rs->wt_count++;
    return 1;
done:
    if (rfd >= 0) {
        close(rfd);
    }
    free(real_root);
    return rc;
}

static SOURCE_DEDUPE_COLD int cmp_wt_root(const void *a, const void *b) {
    return strcmp(((const dedupe_wt *)a)->root_dir, ((const dedupe_wt *)b)->root_dir);
}

static SOURCE_DEDUPE_NOINLINE int open_rel_nofollow(
    int root_fd,
    const char *rel,
    int leaf_flags,
    int *parent_fd_out,
    const char **leaf_out,
    struct stat *lstat_out
) {
    int dir_fd = root_fd;
    const char *p = rel;
    int saved = EINVAL;
    const char *slash;
    while ((slash = strchr(p, '/')) != NULL) {
        size_t slen = (size_t)(slash - p);
        if (slen == 0 || slen > NAME_MAX) {
            goto fail;
        }
        char *seg = source_strdup_n(p, slen);
        if (seg == NULL) {
            saved = ENOMEM;
            goto fail;
        }
        int next_fd = openat(dir_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        saved = errno;
        free(seg);
        close_fd_pair(-1, dir_fd, root_fd);
        dir_fd = next_fd;
        if (dir_fd < 0) {
            goto fail;
        }
        p = slash + 1;
    }
    if (p[0] == '\0') {
        saved = EINVAL;
        goto fail;
    }
    if (leaf_out != NULL) {
        *leaf_out = p;
    }
    int res;
    res = leaf_flags < 0
        ? fstatat(dir_fd, p, lstat_out, AT_SYMLINK_NOFOLLOW)
        : openat(dir_fd, p, leaf_flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (res < 0) {
        saved = errno;
        goto fail;
    }
    if (parent_fd_out != NULL) {
        *parent_fd_out = dir_fd;
    } else {
        close_fd_pair(-1, dir_fd, root_fd);
    }
    return res;
fail:
    close_fd_pair(-1, dir_fd, root_fd);
    errno = saved;
    return -1;
}

static SOURCE_DEDUPE_COLD int cmp_u64(uint64_t a, uint64_t b) {
    return (a > b) - (a < b);
}

static SOURCE_DEDUPE_COLD int cmp_dedupe_file(const void *a, const void *b) {
    const dedupe_file *fa = (const dedupe_file *)a;
    const dedupe_file *fb = (const dedupe_file *)b;
    int c;
    if ((c = cmp_u64((uint64_t)fa->dev, (uint64_t)fb->dev)) != 0 ||
        (c = cmp_u64(fa->size, fb->size)) != 0 ||
        (c = source_oid_cmp(fa->oid, fb->oid)) != 0 ||
#if defined(__linux__)
        (c = (int)fb->read_only - (int)fa->read_only) != 0 ||
#endif
        (c = cmp_u64(((uint64_t)fa->wt_idx << 32) | fa->entry_idx, ((uint64_t)fb->wt_idx << 32) | fb->entry_idx)) != 0) {
        return c;
    }
    return 0;
}

static SOURCE_DEDUPE_COLD int cmp_span_ev(const void *a, const void *b) {
    return cmp_u64(((const span_ev *)a)->pos, ((const span_ev *)b)->pos);
}

#if defined(__linux__)
static SOURCE_DEDUPE_COLD int cmp_span_phys(const void *a, const void *b) {
    const extent_span *sa = *(const extent_span *const *)a;
    const extent_span *sb = *(const extent_span *const *)b;
    int c = cmp_u64(sa->phys, sb->phys);
    return c != 0 ? c : cmp_u64(sa->len, sb->len);
}
#endif

static SOURCE_DEDUPE_COLD int query_extent_range(int fd, uint64_t off, uint64_t rem, extent_info *out) {
    memset(out, 0, sizeof(*out));
    if (fd < 0) {
        out->is_hole = true;
        out->len = rem;
        return 1;
    }
#if defined(__linux__)
    union {
        struct fiemap fm;
        uint8_t raw[sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
    } u;
    memset(&u, 0, sizeof(u));
    u.fm.fm_start = off;
    u.fm.fm_length = rem;
    u.fm.fm_flags = FIEMAP_FLAG_SYNC;
    u.fm.fm_extent_count = 1;
    if (ioctl(fd, FS_IOC_FIEMAP, &u.fm) != 0) {
        return 0;
    }
    if (u.fm.fm_mapped_extents == 0) {
        out->is_hole = true;
        out->len = rem;
        return 1;
    }
    const struct fiemap_extent *fe = &u.fm.fm_extents[0];
    if ((fe->fe_flags & FIEMAP_EXTENT_DATA_INLINE) != 0) {
        return -1;
    }
    if (fe->fe_logical > off) {
        uint64_t gap = fe->fe_logical - off;
        out->is_hole = true;
        out->len = gap < rem ? gap : rem;
        return 1;
    }
    if ((fe->fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC)) != 0 ||
        fe->fe_physical == 0 || fe->fe_length <= off - fe->fe_logical) {
        return 0;
    }
    uint64_t delta = off - fe->fe_logical;
    uint64_t avail = fe->fe_length - delta;
    if ((fe->fe_flags & FIEMAP_EXTENT_SHARED) != 0) {
        out->flags |= EXT_FLAG_SHARED;
    }
    if ((fe->fe_flags & FIEMAP_EXTENT_ENCODED) != 0) {
        out->flags |= EXT_FLAG_ENCODED;
        out->phys = fe->fe_physical;
    } else {
        out->phys = fe->fe_physical + delta;
    }
    out->len = avail < rem ? avail : rem;
    return 1;
#elif defined(__APPLE__)
    struct log2phys l2p = {0, (off_t)rem, (off_t)off};
    if (fcntl(fd, F_LOG2PHYS_EXT, &l2p) != 0 || l2p.l2p_contigbytes <= 0 || l2p.l2p_devoffset == 0) {
        return 0;
    }
    uint64_t step = (uint64_t)l2p.l2p_contigbytes;
    out->len = step > rem ? rem : step;
    if (l2p.l2p_devoffset < 0) {
        out->is_hole = true;
    } else {
        out->phys = (uint64_t)l2p.l2p_devoffset;
    }
    return 1;
#else
    (void)fd;
    (void)off;
    (void)rem;
    return 0;
#endif
}

static SOURCE_DEDUPE_COLD bool push_span(span_vec *sv, extent_span span) {
    if (!source_vec_grow((void **)&sv->items, &sv->cap, sv->count + 1, sizeof(extent_span), 16)) {
        return false;
    }
    sv->items[sv->count++] = span;
    return true;
}

static SOURCE_DEDUPE_NOINLINE int inspect_extent_diff(
    int fd_a,
    int fd_b,
    uint64_t size,
    uint64_t alloc_cap,
    uint32_t owner,
    span_vec *sv,
    bool *mapped_out,
    uint64_t *unshared_out
) {
    uint64_t off = 0;
    uint64_t unshared = 0;
    bool all_mapped = true;
    size_t saved_count = sv != NULL ? sv->count : 0;
#if defined(__linux__)
    uint64_t eb_end = 0;
#endif
    while (off < size) {
        uint64_t rem = size - off;
        extent_info ea;
        extent_info eb;
        int ra = query_extent_range(fd_a, off, rem, &ea);
#if defined(__linux__)
        int rb = ra < 0 ? 0 : query_extent_range(fd_b, off, rem, &eb);
        if (fd_a < 0 && (rb <= 0 || eb.len == 0)) {
            break;
        }
        if (ra < 0 || rb < 0) {
            if (sv != NULL) {
                sv->count = saved_count;
            }
            return ra < 0 ? -3 : -1;
        }
#else
        int rb = query_extent_range(fd_b, off, rem, &eb);
        if (fd_a < 0 && (rb <= 0 || eb.len == 0)) {
            break;
        }
#endif
        if (ra == 0 || rb == 0 || ea.len == 0 || eb.len == 0) {
            all_mapped = false;
            unshared += rem;
            break;
        }
#if defined(__linux__)
        bool in_same_eb = off < eb_end;
        if (!in_same_eb) {
            eb_end = off + eb.len;
        }
#endif
        uint64_t step = ea.len < eb.len ? ea.len : eb.len;
        if (!eb.is_hole &&
            (ea.is_hole || ea.phys != eb.phys
#if defined(__linux__)
             || ((ea.flags ^ eb.flags) & EXT_FLAG_ENCODED) != 0
#endif
            )) {
            unshared += step;
            if (sv != NULL) {
#if defined(__linux__)
                if (fd_a >= 0 && in_same_eb && sv->count > saved_count &&
                    sv->items[sv->count - 1].owner == owner &&
                    sv->items[sv->count - 1].flags == eb.flags &&
                    ((eb.flags & EXT_FLAG_ENCODED) != 0
                         ? sv->items[sv->count - 1].phys == eb.phys
                         : sv->items[sv->count - 1].phys + sv->items[sv->count - 1].len == eb.phys)) {
                    sv->items[sv->count - 1].len += step;
                } else if (!push_span(sv, (extent_span){eb.phys, step, owner, eb.flags})) {
                    sv->count = saved_count;
                    return -2;
                }
#else
                if (!push_span(sv, (extent_span){eb.phys, step, owner})) {
                    sv->count = saved_count;
                    return -2;
                }
#endif
            }
        }
        off += step;
    }
    if (!all_mapped && sv != NULL) {
        sv->count = saved_count;
    }
    if (unshared > alloc_cap) {
        unshared = alloc_cap;
    }
    if (mapped_out != NULL) {
        *mapped_out = all_mapped;
    }
    if (unshared_out != NULL) {
        *unshared_out = unshared;
    }
    return unshared == 0 && size > 0 ? 1 : 0;
}

static SOURCE_DEDUPE_NOINLINE bool compute_cluster_bytes(
    const span_vec *sv,
    const cluster_member *members,
    const dedupe_file *files,
    size_t mcount,
    bool apply_mode,
    uint64_t *bytes_out
) {
    uint64_t unmapped_total = 0;
    uint64_t mapped_alloc_cap = 0;
    for (size_t k = 0; k < mcount; k++) {
        if (apply_mode && !members[k].ok) {
            continue;
        }
        if (!members[k].mapped) {
#if defined(__linux__)
            unmapped_total += apply_mode ? members[k].gained : members[k].unshared_bytes;
#else
            unmapped_total += members[k].unshared_bytes;
#endif
        } else {
            mapped_alloc_cap += files[members[k].file_idx].alloc_bytes;
        }
    }
    uint64_t mapped_total = 0;
    if (sv->count > 0) {
        span_ev *evs = malloc(sv->count * 2u * sizeof(span_ev));
        if (evs == NULL) {
            return false;
        }
        size_t ec = 0;
#if defined(__linux__)
        size_t enc_n = 0;
#endif
#if defined(__linux__)
        uint8_t *peer_ov = NULL;
        const extent_span **ord = NULL;
        size_t ord_n = 0;
        bool has_shared = false;
        for (size_t i = 0; i < sv->count; i++) {
            const extent_span *s = &sv->items[i];
            if ((s->flags & EXT_FLAG_ENCODED) == 0 && s->owner != UINT32_MAX &&
                !(apply_mode && !members[s->owner].ok) && s->len > 0 && s->phys <= UINT64_MAX - s->len) {
                ord_n++;
                if ((s->flags & EXT_FLAG_SHARED) != 0) {
                    has_shared = true;
                }
            }
        }
        if (has_shared && ord_n > 1) {
            peer_ov = calloc(sv->count, sizeof(uint8_t));
            ord = malloc(ord_n * sizeof(const extent_span *));
            if (peer_ov == NULL || ord == NULL) {
                free(peer_ov);
                free(ord);
                free(evs);
                return false;
            }
            size_t oi = 0;
            for (size_t i = 0; i < sv->count; i++) {
                const extent_span *s = &sv->items[i];
                if ((s->flags & EXT_FLAG_ENCODED) == 0 && s->owner != UINT32_MAX &&
                    !(apply_mode && !members[s->owner].ok) && s->len > 0 && s->phys <= UINT64_MAX - s->len) {
                    ord[oi++] = s;
                }
            }
            qsort(ord, ord_n, sizeof(const extent_span *), cmp_span_phys);
            uint64_t b1_end = 0;
            uint64_t b2_end = 0;
            uint32_t b1_own = UINT32_MAX;
            for (size_t i = 0; i < ord_n; i++) {
                const extent_span *s = ord[i];
                uint64_t lim = b1_own != s->owner ? b1_end : b2_end;
                if (lim > s->phys) {
                    peer_ov[(size_t)(s - sv->items)] = 1;
                }
                uint64_t e = s->phys + s->len;
                if (s->owner == b1_own) {
                    if (e > b1_end) {
                        b1_end = e;
                    }
                } else if (e > b1_end) {
                    b2_end = b1_end;
                    b1_end = e;
                    b1_own = s->owner;
                } else if (e > b2_end) {
                    b2_end = e;
                }
            }
            uint64_t m1_st = UINT64_MAX;
            uint64_t m2_st = UINT64_MAX;
            uint32_t m1_own = UINT32_MAX;
            for (size_t i = ord_n; i-- > 0;) {
                const extent_span *s = ord[i];
                uint64_t lim = m1_own != s->owner ? m1_st : m2_st;
                if (lim < s->phys + s->len) {
                    peer_ov[(size_t)(s - sv->items)] = 1;
                }
                if (s->owner == m1_own) {
                    if (s->phys < m1_st) {
                        m1_st = s->phys;
                    }
                } else if (s->phys < m1_st) {
                    m2_st = m1_st;
                    m1_st = s->phys;
                    m1_own = s->owner;
                } else if (s->phys < m2_st) {
                    m2_st = s->phys;
                }
            }
            free(ord);
        }
#endif
        for (size_t i = 0; i < sv->count; i++) {
            const extent_span *s = &sv->items[i];
#if defined(__linux__)
            if ((s->flags & EXT_FLAG_ENCODED) != 0) {
                enc_n++;
                continue;
            }
#endif
            if (s->len == 0 || s->phys > UINT64_MAX - s->len) {
                continue;
            }
            bool held = s->owner == UINT32_MAX || (apply_mode && !members[s->owner].ok);
#if defined(__linux__)
            bool ext_sh = (s->flags & EXT_FLAG_SHARED) != 0 && (peer_ov == NULL || peer_ov[i] == 0);
            int tag = held ? 2 : (ext_sh ? 3 : 1);
#else
            int tag = held ? 2 : 1;
#endif
            evs[ec++] = (span_ev){s->phys, tag};
            evs[ec++] = (span_ev){s->phys + s->len, -tag};
        }
#if defined(__linux__)
        free(peer_ov);
#endif
        qsort(evs, ec, sizeof(span_ev), cmp_span_ev);
        int64_t af = 0;
        int64_t ah = 0;
#if defined(__linux__)
        int64_t as = 0;
#endif
        uint64_t prev_pos = 0;
        for (size_t i = 0; i < ec;) {
            uint64_t pos = evs[i].pos;
            if (i > 0 && pos > prev_pos && ah == 0 &&
#if defined(__linux__)
                (af >= 2 || (af == 1 && as == 0))
#else
                af > 0
#endif
            ) {
                mapped_total += pos - prev_pos;
            }
            while (i < ec && evs[i].pos == pos) {
                int t = evs[i++].tag;
                int d = t > 0 ? 1 : -1;
                int a = t > 0 ? t : -t;
                if (a == 2) {
                    ah += d;
                } else {
                    af += d;
#if defined(__linux__)
                    as += a == 3 ? d : 0;
#endif
                }
            }
            prev_pos = pos;
        }
        free(evs);
#if defined(__linux__)
        if (enc_n > 0) {
            const extent_span **ep = malloc(enc_n * sizeof(const extent_span *));
            if (ep == NULL) {
                return false;
            }
            size_t k = 0;
            for (size_t i = 0; i < sv->count; i++) {
                if ((sv->items[i].flags & EXT_FLAG_ENCODED) != 0) {
                    ep[k++] = &sv->items[i];
                }
            }
            qsort(ep, enc_n, sizeof(const extent_span *), cmp_span_phys);
            for (size_t i = 0; i < enc_n;) {
                uint64_t p = ep[i]->phys;
                size_t fcnt = 0;
                size_t hcnt = 0;
                size_t scnt = 0;
                uint64_t mlen = 0;
                while (i < enc_n && ep[i]->phys == p) {
                    const extent_span *s = ep[i++];
                    bool held = s->owner == UINT32_MAX || (apply_mode && !members[s->owner].ok);
                    if (held) {
                        hcnt++;
                    } else {
                        fcnt++;
                        if ((s->flags & EXT_FLAG_SHARED) != 0) {
                            scnt++;
                        }
                        if (s->len > mlen) {
                            mlen = s->len;
                        }
                    }
                }
                if (hcnt == 0 && (fcnt >= 2 || (fcnt == 1 && scnt == 0))) {
                    mapped_total += mlen;
                }
            }
            free(ep);
        }
#endif
    }
    if (mapped_total > mapped_alloc_cap) {
        mapped_total = mapped_alloc_cap;
    }
    *bytes_out += unmapped_total + mapped_total;
    return true;
}

static SOURCE_DEDUPE_COLD bool pread_exact(int fd, uint8_t *buf, size_t want, uint64_t off) {
    for (size_t got = 0; got < want;) {
        ssize_t n = pread(fd, buf + got, want - got, (off_t)(off + got));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static SOURCE_DEDUPE_NOINLINE int compare_fds_equal(int fd_a, int fd_b, uint64_t expected_size, uint8_t *cmp_buf) {
    int fds[2] = {fd_a, fd_b};
    for (uint64_t off = 0; off < expected_size;) {
        uint64_t rem = expected_size - off;
        size_t want = rem > DEDUPE_CMP_BUFSZ ? DEDUPE_CMP_BUFSZ : (size_t)rem;
        for (int k = 0; k < 2; k++) {
            if (!pread_exact(fds[k], cmp_buf + (size_t)k * DEDUPE_CMP_BUFSZ, want, off)) {
                return -1;
            }
        }
        if (memcmp(cmp_buf, cmp_buf + DEDUPE_CMP_BUFSZ, want) != 0) {
            return 0;
        }
        off += want;
    }
    struct stat st;
    for (int k = 0; k < 2; k++) {
        if (fstat(fds[k], &st) != 0 || (uint64_t)st.st_size != expected_size) {
            return -1;
        }
    }
    return 1;
}

static SOURCE_DEDUPE_NOINLINE bool stat_matches_candidate(const struct stat *st, const dedupe_file *f) {
    const struct timespec *mt = &DEDUPE_STAT_MTIME(st);
    const struct timespec *ct = &DEDUPE_STAT_CTIME(st);
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_blocks != 0 &&
           (((uint64_t)st->st_dev ^ (uint64_t)f->dev) |
            ((uint64_t)st->st_ino ^ (uint64_t)f->ino) |
            ((uint64_t)st->st_size ^ f->size) |
            (uint64_t)(mt->tv_sec ^ f->mtime.tv_sec) | (uint64_t)(mt->tv_nsec ^ f->mtime.tv_nsec) |
            (uint64_t)(ct->tv_sec ^ f->ctime.tv_sec) | (uint64_t)(ct->tv_nsec ^ f->ctime.tv_nsec)) == 0;
}

static SOURCE_DEDUPE_NOINLINE int open_verified_file(
    const dedupe_wt *wt,
    const dedupe_file *f,
    int open_flags,
    int *dirfd_out,
    const char **leaf_out,
    struct stat *st_out
) {
    int dirfd = -1;
    int fd = open_rel_nofollow(wt->root_fd, wt->index.entries[f->entry_idx].path, open_flags,
                               dirfd_out != NULL ? &dirfd : NULL, leaf_out, NULL);
    if (fd < 0) {
        return is_dirty_open_err(errno) ? -2 : -1;
    }
    struct stat st;
    struct stat *stp = st_out != NULL ? st_out : &st;
    if (fstat(fd, stp) != 0 || !stat_matches_candidate(stp, f)) {
        close_fd_pair(fd, dirfd, wt->root_fd);
        return -2;
    }
    if (dirfd_out != NULL) {
        *dirfd_out = dirfd;
    }
    return fd;
}

#if defined(__linux__)
static SOURCE_DEDUPE_COLD bool fd_is_nocow(int fd) {
    int flags = 0;
    return ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0 && (flags & FS_NOCOW_FL) != 0;
}

static SOURCE_DEDUPE_COLD int apply_dedupe_linux(
    int donor_fd,
    int target_fd,
    uint64_t size,
    uint64_t alloc_cap,
    uint64_t before_unshared,
    span_vec *sv,
    uint64_t *reclaimed_out
) {
    *reclaimed_out = 0;
    uint64_t off = 0;
    int ret = 0;
    while (off < size) {
        uint64_t rem = size - off;
        union {
            struct file_dedupe_range range;
            uint8_t raw[sizeof(struct file_dedupe_range) + sizeof(struct file_dedupe_range_info)];
        } arg;
        memset(&arg, 0, sizeof(arg));
        arg.range.src_offset = off;
        arg.range.src_length = rem > DEDUPE_CHUNK_MAX ? DEDUPE_CHUNK_MAX : rem;
        arg.range.dest_count = 1;
        arg.range.info[0].dest_fd = (int64_t)target_fd;
        arg.range.info[0].dest_offset = off;
        if (ioctl(donor_fd, FIDEDUPERANGE, &arg.range) < 0) {
            int err = errno;
            if (err == EINTR) {
                continue;
            }
            ret = (off == 0 && (err == EOPNOTSUPP || err == ENOSYS || err == EXDEV || err == EINVAL)) ? -2 : -1;
            break;
        }
        int32_t st = arg.range.info[0].status;
        if (st != FILE_DEDUPE_RANGE_SAME) {
            if (st == FILE_DEDUPE_RANGE_DIFFERS) {
                ret = 1;
            } else if (off == 0 && (st == -EOPNOTSUPP || st == -ENOSYS || st == -EXDEV || st == -EINVAL)) {
                ret = -2;
            } else {
                ret = -1;
            }
            break;
        }
        uint64_t done = (uint64_t)arg.range.info[0].bytes_deduped;
        if (done == 0) {
            break;
        }
        off += done;
    }
    if (ret == 0 && off == 0) {
        ret = -1;
    }
    if (off > 0) {
        uint64_t after_unshared = 0;
        int irc = inspect_extent_diff(donor_fd, target_fd, size, alloc_cap, UINT32_MAX, sv, NULL, &after_unshared);
        if (irc == -2) {
            return -3;
        }
        if (irc >= 0) {
            *reclaimed_out = before_unshared > after_unshared ? (before_unshared - after_unshared) : 0;
        } else {
            *reclaimed_out = off < before_unshared ? off : before_unshared;
        }
    }
    return ret;
}
#elif defined(__APPLE__)
static SOURCE_DEDUPE_NOINLINE bool acl_check_or_clear(int fd, bool clear) {
    errno = 0;
    acl_t a = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (a == NULL) {
        int err = errno;
        return clear == (err == ENOENT || err == ENOTSUP);
    }
    bool ok;
    if (!clear) {
        acl_entry_t ent = NULL;
        ok = acl_get_entry(a, ACL_FIRST_ENTRY, &ent) == 0;
    } else {
        acl_t empty = acl_init(0);
        ok = empty != NULL && acl_set_fd_np(fd, empty, ACL_TYPE_EXTENDED) == 0;
        if (empty != NULL) {
            acl_free(empty);
        }
    }
    acl_free(a);
    return ok;
}

static SOURCE_DEDUPE_COLD int apply_dedupe_darwin(
    int donor_dirfd,
    const char *donor_name,
    int dst_dirfd,
    const char *dst_name,
    int target_fd,
    const dedupe_file *target,
    const struct stat *target_st,
    uint8_t *cmp_buf,
    char *tmp_name
) {
    snprintf(tmp_name, 64, ".source-dedupe-%lx-%u", (unsigned long)getpid(), (unsigned int)arc4random());
    if (clonefileat(donor_dirfd, donor_name, dst_dirfd, tmp_name, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) != 0) {
        return -1;
    }
    int rc = -1;
    int tfd = openat(dst_dirfd, tmp_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (tfd >= 0) {
        struct stat tmp_st;
        if (fstat(tfd, &tmp_st) == 0 && S_ISREG(tmp_st.st_mode)) {
            bool flags_ok = (tmp_st.st_flags & (SF_IMMUTABLE | SF_APPEND)) == 0 &&
                            ((tmp_st.st_flags & DEDUPE_APFS_CLEAR_FLAGS) == 0 ||
                             fchflags(tfd, tmp_st.st_flags & ~(uint32_t)DEDUPE_APFS_CLEAR_FLAGS) == 0);
            int cmp = flags_ok ? compare_fds_equal(tfd, target_fd, target->size, cmp_buf) : -1;
            if (cmp == 0) {
                rc = 1;
            } else if (cmp == 1) {
                mode_t want_mode = (mode_t)(target_st->st_mode & 07777u);
                struct timespec times[2] = {target_st->st_atimespec, target_st->st_mtimespec};
                if (((tmp_st.st_mode & 0200u) != 0 || fchmod(tfd, (mode_t)(want_mode | 0200u)) == 0) &&
                    (tmp_st.st_gid == target_st->st_gid || fchown(tfd, (uid_t)-1, target_st->st_gid) == 0) &&
                    acl_check_or_clear(tfd, true) &&
                    source_darwin_xattrs_op(tfd, NULL, -1, true, true) &&
                    fchmod(tfd, want_mode) == 0 &&
                    futimens(tfd, times) == 0) {
                    if (fstatat(dst_dirfd, dst_name, &tmp_st, AT_SYMLINK_NOFOLLOW) != 0 ||
                        !stat_matches_candidate(&tmp_st, target)) {
                        rc = 1;
                    } else if (renameat(dst_dirfd, tmp_name, dst_dirfd, dst_name) == 0) {
                        rc = 0;
                    }
                }
            }
        }
        close(tfd);
    }
    if (rc != 0) {
        (void)unlinkat(dst_dirfd, tmp_name, 0);
    }
    return rc;
}
#endif

static SOURCE_DEDUPE_COLD int process_group(
    dedupe_wt *wts,
    const dedupe_file *files,
    size_t n,
    const source_dedupe_opts *opts,
    bool any_cow,
    uint8_t *cmp_buf,
    char *tmp_name,
    source_dedupe_report *rep,
    bool *saw_unsupported_io
) {
    bool dev_cow_ok = false;
#if defined(__linux__)
    bool dev_unreliable = false;
#endif
    for (size_t i = 0; i < n; i++) {
        const dedupe_wt *w = &wts[files[i].wt_idx];
        dev_cow_ok = dev_cow_ok || w->cow_ok;
#if defined(__linux__)
        dev_unreliable = dev_unreliable || !w->probe_reliable;
#endif
    }
    if (any_cow && !dev_cow_ok) {
#if defined(__linux__)
        if (!dev_unreliable) {
            rep->skipped_other += n - 1;
            return 0;
        }
#else
        rep->skipped_other += n - 1;
        return 0;
#endif
    }
    cluster_member *members = calloc(n, sizeof(cluster_member) + 1u);
    if (members == NULL) {
        return -1;
    }
    uint8_t *state = (uint8_t *)(members + n);
    span_vec sv = {NULL, 0, 0};
    int ret = 0;
#if defined(__APPLE__)
    uid_t my_uid = geteuid();
#endif
    for (size_t di = 0; di < n && ret == 0; di++) {
        if ((state[di] & 1u) != 0) {
            continue;
        }
        const dedupe_file *donor = &files[di];
        const dedupe_wt *dwt = &wts[donor->wt_idx];
        int donor_dirfd = -1;
#if defined(__APPLE__)
        const char *donor_leaf = NULL;
        int donor_fd = open_verified_file(dwt, donor, O_RDONLY, &donor_dirfd, &donor_leaf, NULL);
#else
        int donor_fd = open_verified_file(dwt, donor, O_RDONLY, NULL, NULL, NULL);
#endif
        state[di] |= 1u;
        if (donor_fd < 0) {
            record_skip(rep, donor_fd == -2);
            continue;
        }
#if defined(__linux__)
        bool donor_nocow = fd_is_nocow(donor_fd);
#endif
        size_t mcount = 0;
        sv.count = 0;
        for (size_t ti = di + 1; ti < n; ti++) {
            if ((state[ti] & 1u) != 0) {
                continue;
            }
            int tfd = -1;
            const dedupe_file *tf = &files[ti];
            if (tf->ino == donor->ino) {
                goto skip_other;
            }
            dedupe_wt *twt = &wts[tf->wt_idx];
            struct stat tst;
            tfd = open_verified_file(twt, tf, O_RDONLY, NULL, NULL, &tst);
            if (tfd < 0) {
                state[ti] |= 1u;
                record_skip(rep, tfd == -2);
                continue;
            }
#if defined(__linux__)
            if (fd_is_nocow(tfd) != donor_nocow) {
                close(tfd);
                continue;
            }
#elif defined(__APPLE__)
            if (tst.st_flags != 0 || tst.st_uid != my_uid ||
                acl_check_or_clear(tfd, false) || source_darwin_xattrs_op(tfd, NULL, -1, false, true)) {
                goto skip_other;
            }
#endif
            size_t sv_mark = sv.count;
            bool mapped = false;
            uint64_t unshared = 0;
#if defined(__linux__)
            int sh = inspect_extent_diff(donor_fd, tfd, tf->size, tf->alloc_bytes, (uint32_t)mcount, tf->read_only ? NULL : &sv, &mapped, &unshared);
#else
            int sh = inspect_extent_diff(donor_fd, tfd, tf->size, tf->alloc_bytes, (uint32_t)mcount, &sv, &mapped, &unshared);
#endif
            if (sh == -2) {
                close(tfd);
                ret = -1;
                break;
            }
#if defined(__linux__)
            if (sh == -3) {
                close(tfd);
                rep->skipped_other++;
                break;
            }
            if (sh < 0) {
                goto skip_other;
            }
#endif
            if (sh > 0) {
                rep->skipped_already_shared++;
                goto mark_matched;
            }
            int eq = compare_fds_equal(donor_fd, tfd, tf->size, cmp_buf);
            if (eq < 0) {
                sv.count = sv_mark;
                goto skip_other;
            }
            if (eq == 0) {
                sv.count = sv_mark;
                state[ti] |= 2u;
                goto close_target;
            }
#if defined(__linux__)
            if (tf->read_only) {
                if (inspect_extent_diff(-1, tfd, tf->size, 0, UINT32_MAX, &sv, NULL, NULL) == -2) {
                    close(tfd);
                    ret = -1;
                    break;
                }
                goto skip_other;
            }
#endif
#if defined(__linux__)
            members[mcount++] = (cluster_member){ti, unshared, 0, mapped, false};
#else
            members[mcount++] = (cluster_member){ti, unshared, mapped, false};
#endif
        mark_matched:
            state[di] |= 4u;
            state[ti] |= 5u;
            goto close_target;
        skip_other:
            state[ti] |= 1u;
            rep->skipped_other++;
        close_target:
            if (tfd >= 0) {
                close(tfd);
            }
        }
        if (ret == 0 && mcount > 0) {
            if (inspect_extent_diff(-1, donor_fd, donor->size, 0, UINT32_MAX, &sv, NULL, NULL) == -2 ||
                !compute_cluster_bytes(&sv, members, files, mcount, false, &rep->reclaimable_bytes)) {
                ret = -1;
            } else {
                rep->candidate_files += mcount;
            }
            if (ret == 0 && opts->apply) {
                bool any_applied = false;
                for (size_t k = 0; k < mcount; k++) {
                    cluster_member *cm = &members[k];
                    const dedupe_file *tf = &files[cm->file_idx];
                    dedupe_wt *twt = &wts[tf->wt_idx];
                    int dst_dirfd = -1;
#if defined(__linux__)
                    int tfd = open_verified_file(twt, tf, O_RDWR, NULL, NULL, NULL);
#else
                    const char *dst_leaf = NULL;
                    struct stat tst;
                    int tfd = open_verified_file(twt, tf, O_RDONLY, &dst_dirfd, &dst_leaf, &tst);
#endif
                    if (tfd < 0) {
                        record_skip(rep, tfd == -2);
                        continue;
                    }
#if defined(__linux__)
                    uint64_t gained = 0;
                    (void)tmp_name;
                    int arc = apply_dedupe_linux(donor_fd, tfd, tf->size, tf->alloc_bytes, cm->unshared_bytes, &sv, &gained);
#elif defined(__APPLE__)
                    int arc = apply_dedupe_darwin(donor_dirfd, donor_leaf, dst_dirfd, dst_leaf, tfd, tf, &tst, cmp_buf, tmp_name);
#endif
                    close_fd_pair(tfd, dst_dirfd, twt->root_fd);
#if defined(__linux__)
                    if (arc == -3) {
                        ret = -1;
                        break;
                    }
                    if (arc == -2 && saw_unsupported_io != NULL) {
                        *saw_unsupported_io = true;
                    }
                    cm->gained = gained;
#else
                    (void)saw_unsupported_io;
                    if (arc == 0) {
                        twt->index_dirty = true;
                    }
#endif
                    if (arc == 0) {
                        cm->ok = true;
                        any_applied = true;
                        rep->deduped_files++;
                    } else {
#if defined(__linux__)
                        if (gained > 0) {
                            cm->ok = true;
                            any_applied = true;
                        }
#endif
                        record_skip(rep, arc > 0);
                    }
                }
                if (ret == 0 && any_applied &&
                    !compute_cluster_bytes(&sv, members, files, mcount, true, &rep->reclaimed_bytes)) {
                    ret = -1;
                }
            }
        }
        close_fd_pair(donor_fd, donor_dirfd, dwt->root_fd);
    }
    if (ret == 0) {
        for (size_t i = 0; i < n; i++) {
            if ((state[i] & 2u) != 0 && (state[i] & 4u) == 0 && !wts[files[i].wt_idx].trust_ctime) {
                rep->skipped_dirty++;
            }
        }
    }
    free(sv.items);
    free(members);
    return ret;
}

#if defined(__linux__)
typedef struct {
    uint32_t blocksize;
    uint32_t rtextsize;
    uint32_t agblocks;
    uint32_t agcount;
    uint32_t logblocks;
    uint32_t sectsize;
    uint32_t inodesize;
    uint32_t imaxpct;
    uint64_t datablocks;
    uint64_t rtblocks;
    uint64_t rtextents;
    uint64_t logstart;
    uint8_t uuid[16];
    uint32_t sunit;
    uint32_t swidth;
    int32_t version;
    uint32_t flags;
    uint32_t logsectsize;
    uint32_t rtsectsize;
    uint32_t dirblocksize;
} source_xfs_geom_v1;

static SOURCE_DEDUPE_COLD bool probe_linux_cow_noalloc(int dir_fd, const char *fs, bool *cow_out) {
    if (strcmp(fs, "xfs") == 0) {
        source_xfs_geom_v1 geom;
        memset(&geom, 0, sizeof(geom));
        if (dir_fd >= 0 && ioctl(dir_fd, _IOR('X', 100, source_xfs_geom_v1), &geom) == 0) {
            *cow_out = (geom.flags & (1u << 20)) != 0u;
            return true;
        }
        return false;
    }
    if (strcmp(fs, "btrfs") == 0 || strcmp(fs, "bcachefs") == 0) {
        *cow_out = true;
        return true;
    }
    if (strcmp(fs, "ext4") == 0 || strcmp(fs, "tmpfs") == 0) {
        *cow_out = false;
        return true;
    }
    return false;
}

static SOURCE_DEDUPE_COLD bool fs_may_support_dedupe(const char *fs) {
    return strcmp(fs, "xfs") == 0 || strcmp(fs, "btrfs") == 0 ||
           strcmp(fs, "bcachefs") == 0 || strcmp(fs, "overlayfs") == 0;
}
#endif

SOURCE_DEDUPE_COLD int source_dedupe_run(
    const char *start_dir,
    const source_dedupe_opts *opts,
    source_dedupe_report *report_out,
    char *err_out,
    size_t err_sz
) {
    double t_start = source_now_ms();
    source_bump_nofile();
    memset(report_out, 0, sizeof(*report_out));
    source_copy_cstr(report_out->filesystem, sizeof(report_out->filesystem), "unknown");

    const char *fatal_msg = NULL;
    dedupe_run_state *rs = calloc(1, sizeof(*rs));
    if (rs == NULL) {
        goto fail_oom;
    }
    source_repo *repo = &rs->repo;
    char (*scratch)[SOURCE_PATH_MAX] = rs->scratch;
    struct stat st;

    bool has_index_override = false;
    const char *env_idx = source_getenv_nonempty("GIT_INDEX_FILE");
    bool repo_ok = false;
    if (!env_idx && !source_repo_env()) {
        repo_ok = source_repo_discover(start_dir, repo) == SOURCE_OK;
    } else {
        static const char *const k_rev_argv[] = {"rev-parse", "--git-dir", "--git-common-dir", "--is-bare-repository", NULL};
        static const char *const k_top_argv[] = {"rev-parse", "--show-toplevel", NULL};
        const char *gl[3];
        if (run_git_split(rs, start_dir, k_rev_argv, gl, 3, NULL) >= 3 &&
            resolve_path_from(start_dir, gl[0], true, repo->git_dir) &&
            resolve_path_from(start_dir, gl[1], true, repo->common_dir)) {
            repo->is_bare = strcmp(gl[2], "true") == 0;
            if (run_git_resolve_one(rs, start_dir, k_top_argv, NULL, true, repo->top_level)) {
                repo->is_bare = false;
            }
            repo_ok = true;
        }
    }
    if (repo_ok && env_idx != NULL) {
        static const char *const k_idx_argv[] = {"rev-parse", "--git-path", "index", NULL};
        repo_ok = run_git_resolve_one(rs, start_dir, k_idx_argv, env_idx, false, rs->index_override);
        has_index_override = repo_ok;
    }

    if (!repo_ok) {
        fatal_msg = "not a git repository";
        goto finish;
    }

    (void)source_config_load(repo->git_dir, repo->common_dir, repo->is_bare ? repo->git_dir : repo->top_level, NULL, &rs->base_cfg, NULL);

    size_t sort_start = 0;
    if (!has_index_override && !rs->base_cfg.is_bare) {
        const char *cw_argv[] = {"--git-dir", repo->common_dir, "config", "--get", "core.worktree", NULL};
        const char *cw_line = NULL;
        int cw_rc = 0;
        size_t cw_n = run_git_split(rs, repo->common_dir, cw_argv, &cw_line, 1, &cw_rc);
        if (cw_rc != 0 && cw_rc != 1) {
            fatal_msg = "failed to query git configuration";
            goto finish;
        }
        int main_rc = 0;
        bool has_main = false;
        if (cw_n >= 1 && cw_line[0] != '\0') {
            has_main = resolve_path_from(repo->common_dir, cw_line, true, scratch[0]);
        } else {
            const char *base = strrchr(repo->common_dir, '/');
            has_main = base != NULL && strcmp(base, "/.git") == 0 &&
                       lstat(repo->common_dir, &st) == 0 && S_ISDIR(st.st_mode) &&
                       source_path_dirname(repo->common_dir, scratch[0], SOURCE_PATH_MAX) == SOURCE_OK;
        }
        if (has_main) {
            main_rc = add_wt_unique(rs, scratch[0], repo->common_dir, NULL);
        }
        if (main_rc < 0) {
            goto fail_oom;
        }
        sort_start = main_rc > 0 ? 1 : 0;
    }
    if (!repo->is_bare && repo->top_level[0] != '\0' &&
        add_wt_unique(rs, repo->top_level, repo->git_dir, has_index_override ? rs->index_override : NULL) < 0) {
        goto fail_oom;
    }
    if (!has_index_override) {
        DIR *d = source_opendir_joined(repo->common_dir, "worktrees", scratch[0], SOURCE_PATH_MAX);
        if (d != NULL) {
            while (source_readdir_joined(d, scratch[0], scratch[1], SOURCE_PATH_MAX) != NULL) {
                if (source_resolve_admin_wt_root(scratch[1], 1u | 2u | 4u | 8u, rs->index_override, SOURCE_PATH_MAX) &&
                    add_wt_unique(rs, rs->index_override, scratch[1], NULL) < 0) {
                    closedir(d);
                    goto fail_oom;
                }
            }
            closedir(d);
        }
        if (rs->wt_count > sort_start + 1) {
            qsort(rs->wts + sort_start, rs->wt_count - sort_start, sizeof(dedupe_wt), cmp_wt_root);
        }
    }
    dedupe_wt *wts = rs->wts;
    size_t wt_count = rs->wt_count;

#if defined(__linux__)
    bool any_linux_probe_pending = false;
#endif
    size_t rep_wt_idx = SIZE_MAX;
    for (size_t i = 0; i < wt_count; i++) {
        for (size_t k = 0; k < i; k++) {
            if (wts[k].root_dev == wts[i].root_dev && wts[k].probe_reliable) {
                set_wt_probe(&wts[i], wts[k].cow_ok, true, wts[k].fs_type);
                goto wt_probed;
            }
        }
        {
            const char *cands[3] = {wts[i].root_dir, wts[i].git_dir, repo->common_dir};
            const char *probe_dir = cands[0];
            bool probe_writable = false;
            for (int ai = 0; ai < 3; ai++) {
                if (access(cands[ai], W_OK) == 0 &&
                    (ai == 0 || (stat(cands[ai], &st) == 0 && st.st_dev == wts[i].root_dev))) {
                    probe_dir = cands[ai];
                    probe_writable = true;
                    break;
                }
            }
            (void)source_cow_probe(probe_dir, probe_dir, &rs->probe);
#if defined(__linux__)
            bool cow_ok = rs->probe.supported;
            bool reliable = cow_ok || strncmp(rs->probe.detail, "FICLONE unsupported", 19) == 0;
            if (!reliable && probe_linux_cow_noalloc(wts[i].root_fd, rs->probe.fs_type, &cow_ok)) {
                reliable = true;
            }
            (void)probe_writable;
            set_wt_probe(&wts[i], cow_ok, reliable, rs->probe.fs_type);
#else
            set_wt_probe(&wts[i], rs->probe.supported, rs->probe.supported || probe_writable, rs->probe.fs_type);
#endif
            for (size_t k = 0; wts[i].probe_reliable && k < i; k++) {
                if (wts[k].root_dev == wts[i].root_dev && !wts[k].probe_reliable) {
                    set_wt_probe(&wts[k], wts[i].cow_ok, true, rs->probe.fs_type);
                }
            }
        }
    wt_probed:
        if (wts[i].cow_ok && (rep_wt_idx == SIZE_MAX || strcmp(wts[i].root_dir, repo->top_level) == 0)) {
            rep_wt_idx = i;
        }
    }
#if defined(__linux__)
    for (size_t i = 0; i < wt_count; i++) {
        if (!wts[i].cow_ok && !wts[i].probe_reliable && fs_may_support_dedupe(wts[i].fs_type)) {
            any_linux_probe_pending = true;
        }
    }
#endif
    const char *fs_name;
    if (wt_count > 0) {
        fs_name = wts[rep_wt_idx != SIZE_MAX ? rep_wt_idx : 0].fs_type;
        report_out->cow_supported = rep_wt_idx != SIZE_MAX;
    } else {
        (void)source_cow_probe(repo->common_dir, repo->common_dir, &rs->probe);
        fs_name = rs->probe.fs_type;
        bool cow_ok = rs->probe.supported;
#if defined(__linux__)
        if (!cow_ok && strncmp(rs->probe.detail, "FICLONE unsupported", 19) != 0) {
            int bfd = open(repo->common_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            (void)probe_linux_cow_noalloc(bfd, fs_name, &cow_ok);
            close_fd_pair(bfd, -1, -1);
        }
#endif
        report_out->cow_supported = cow_ok;
    }
    source_copy_cstr(report_out->filesystem, sizeof(report_out->filesystem), fs_name);

#if defined(__linux__)
    if (opts->apply && !report_out->cow_supported && !any_linux_probe_pending) {
#else
    if (opts->apply && !report_out->cow_supported) {
#endif
        fatal_msg = "copy-on-write deduplication is not supported on this filesystem";
    }
#if defined(__linux__)
    int scan_fflags = (geteuid() != getuid() || getegid() != getgid()) ? AT_EACCESS : 0;
#endif
    for (size_t w = 0; fatal_msg == NULL && w < wt_count; w++) {
        dedupe_wt *wt = &wts[w];
        (void)source_config_load(wt->git_dir, repo->common_dir, wt->root_dir, NULL, &rs->base_cfg, NULL);
        wt->trust_ctime = rs->base_cfg.trust_ctime;
        if (source_index_read(wt->index_path, rs->base_cfg.hash_alg, &wt->index) != SOURCE_OK) {
            if (lstat(wt->index_path, &st) != 0 && errno == ENOENT) {
                continue;
            }
            fatal_msg = "failed to read git index";
            break;
        }
        wt->loaded = true;
        if (wt->index.has_split_or_sparse) {
            fatal_msg = "split or sparse index is not supported by src dedupe";
            break;
        }
        report_out->worktrees_scanned++;
        const char *prev_cp = NULL;
        for (size_t i = 0; i < wt->index.count; i++) {
            const source_index_entry *e = &wt->index.entries[i];
            if ((e->flags & SOURCE_CE_STAGEMASK) != 0) {
                if (prev_cp != NULL && strcmp(e->path, prev_cp) == 0) {
                    continue;
                }
                prev_cp = e->path;
                report_out->files_scanned++;
                goto scan_dirty;
            }
            prev_cp = NULL;
            report_out->files_scanned++;
            if ((e->mode != 0100644u && e->mode != 0100755u) ||
                (e->ext_flags & SOURCE_CE_EXT_SKIP_WORKTREE) != 0 ||
                (e->flags & SOURCE_CE_VALID) != 0 ||
                !source_path_is_safe(e->path, e->path_len)) {
                goto scan_other;
            }
            if ((e->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) != 0) {
                goto scan_dirty;
            }
#if defined(__linux__)
            int scan_dirfd = -1;
            const char *scan_leaf = NULL;
            if (open_rel_nofollow(wt->root_fd, e->path, -1, &scan_dirfd, &scan_leaf, &st) != 0) {
                record_skip(report_out, is_dirty_open_err(errno));
                continue;
            }
            bool scan_ro = S_ISREG(st.st_mode) && faccessat(scan_dirfd, scan_leaf, W_OK, scan_fflags) != 0;
            close_fd_pair(-1, scan_dirfd, wt->root_fd);
#else
            if (open_rel_nofollow(wt->root_fd, e->path, -1, NULL, NULL, &st) != 0) {
                record_skip(report_out, is_dirty_open_err(errno));
                continue;
            }
#endif
            if (!S_ISREG(st.st_mode)) {
                goto scan_dirty;
            }
            if (st.st_nlink > 1 || (e->file_size == 0 && st.st_size == 0 && source_oid_is_empty_blob(&e->oid))) {
                goto scan_other;
            }
            if (!source_index_entry_is_certifiable(e, &wt->index.index_mtime) ||
                !source_index_entry_matches_stat_ex(e, &st, wt->trust_ctime, rs->base_cfg.file_mode, false)) {
                goto scan_dirty;
            }
            if (st.st_size > 0 && ((uint64_t)st.st_size >= 0x100000000ULL || e->file_size == 0x80000000u)) {
                uint64_t blob_sz = 0;
                if ((!rs->large_odb_open &&
                     !(rs->large_odb_open = source_odb_open(&rs->large_odb, repo->common_dir, rs->base_cfg.hash_alg) == SOURCE_OK)) ||
                    source_odb_blob_size(&rs->large_odb, &e->oid, &blob_sz) != SOURCE_OK ||
                    blob_sz != (uint64_t)st.st_size) {
                    goto scan_dirty;
                }
            }
            if (st.st_size == 0 || st.st_blocks == 0) {
                goto scan_other;
            }
            if (!source_vec_grow((void **)&rs->files, &rs->file_cap, rs->file_count + 1, sizeof(dedupe_file), 256)) {
                goto fail_oom;
            }
            uint64_t fsz = (uint64_t)st.st_size;
            uint64_t blk_bytes = (uint64_t)st.st_blocks * 512ULL;
            dedupe_file *df = &rs->files[rs->file_count++];
            df->dev = st.st_dev;
            df->ino = st.st_ino;
            df->size = fsz;
            df->alloc_bytes = blk_bytes < fsz ? blk_bytes : fsz;
            df->oid = &e->oid;
            df->wt_idx = (uint32_t)w;
            df->entry_idx = (uint32_t)i;
            df->mtime = DEDUPE_STAT_MTIME(&st);
            df->ctime = DEDUPE_STAT_CTIME(&st);
#if defined(__linux__)
            df->read_only = scan_ro;
#endif
            continue;
        scan_dirty:
            report_out->skipped_dirty++;
            continue;
        scan_other:
            report_out->skipped_other++;
        }
    }
    bool saw_unsupported = false;
    if (fatal_msg == NULL && rs->file_count > 1) {
        dedupe_file *files = rs->files;
        size_t file_count = rs->file_count;
        qsort(files, file_count, sizeof(dedupe_file), cmp_dedupe_file);
        uint8_t *cmp_buf = malloc(DEDUPE_CMP_BUFSZ * 2u);
        if (cmp_buf == NULL) {
            goto fail_oom;
        }
        for (size_t i = 0; i < file_count;) {
            size_t j = i + 1;
            while (j < file_count &&
                   files[j].dev == files[i].dev &&
                   files[j].size == files[i].size &&
                   source_oid_eq(files[j].oid, files[i].oid)) {
                j++;
            }
            if (j - i >= 2 &&
                process_group(wts, files + i, j - i, opts, report_out->cow_supported, cmp_buf, scratch[0], report_out, &saw_unsupported) != 0) {
                free(cmp_buf);
                goto fail_oom;
            }
            i = j;
        }
        free(cmp_buf);
    }
#if defined(__linux__)
    if (fatal_msg == NULL && opts->apply && !report_out->cow_supported) {
        if (report_out->deduped_files > 0) {
            report_out->cow_supported = true;
        } else if (saw_unsupported) {
            fatal_msg = "copy-on-write deduplication is not supported on this filesystem";
        }
    }
#else
    (void)saw_unsupported;
#endif

#if defined(__APPLE__)
    for (size_t i = 0; fatal_msg == NULL && opts->apply && i < wt_count; i++) {
        if (!wts[i].index_dirty) {
            continue;
        }
        const char *uargv[] = {"--git-dir", wts[i].git_dir, "--work-tree", wts[i].root_dir, "update-index", "-q", "--refresh", NULL};
        int urc = 0;
        (void)run_git_split(rs, wts[i].root_dir, uargv, NULL, 0, &urc);
        if (urc != 0 && urc != 1) {
            fatal_msg = "failed to refresh git index after dedupe";
            break;
        }
    }
#endif

    if (0) {
    fail_oom:
        fatal_msg = "out of memory";
    }
finish:
    if (rs != NULL) {
        if (rs->large_odb_open) {
            source_odb_close(&rs->large_odb);
        }
        free(rs->files);
        for (size_t i = 0; i < rs->wt_count; i++) {
            free_dedupe_wt(&rs->wts[i]);
        }
        free(rs->wts);
        source_buf_free(&rs->ob);
        free(rs);
    }
    if (fatal_msg != NULL && err_out != NULL && err_sz > 0) {
        source_copy_cstr(err_out, err_sz, fatal_msg);
    }
    report_out->elapsed_ms = source_now_ms() - t_start;
    return fatal_msg != NULL ? 128 : 0;
}

static SOURCE_DEDUPE_COLD void format_bytes(uint64_t bytes, char *out) {
    static const char k_units[][4] = {"B", "KiB", "MiB", "GiB"};
    unsigned u = 0;
    while (u < 3 && bytes >= (1024ULL << (u * 10))) {
        u++;
    }
    if (u == 0) {
        snprintf(out, 32, "%llu B", (unsigned long long)bytes);
        return;
    }
    unsigned sh = u * 10;
    uint64_t tenths = (bytes * 10ULL + (1ULL << (sh - 1))) >> sh;
    snprintf(out, 32, "%llu.%llu %s", (unsigned long long)(tenths / 10ULL), (unsigned long long)(tenths % 10ULL), k_units[u]);
}

SOURCE_DEDUPE_COLD int source_cmd_dedupe(const source_dedupe_opts *opts) {
    source_dedupe_report rep;
    char err_msg[256];
    int rc = source_dedupe_run(NULL, opts, &rep, err_msg, sizeof(err_msg));
    if (rc != 0) {
        return source_error(opts->json_output, err_msg, rc);
    }
    if (opts->json_output) {
        static const char k_tf[][6] = {"false", "true"};
        source_buf j = {0};
        (void)source_buf_appendf(
            &j, "{\"ok\":true,\"dry_run\":%s,\"worktrees_scanned\":%" PRIu64 ",\"files_scanned\":%" PRIu64
            ",\"candidate_files\":%" PRIu64 ",\"deduped_files\":%" PRIu64
            ",\"skipped_already_shared\":%" PRIu64 ",\"skipped_dirty\":%" PRIu64 ",\"skipped_other\":%" PRIu64
            ",\"reclaimable_bytes\":%" PRIu64 ",\"reclaimed_bytes\":%" PRIu64,
            k_tf[!opts->apply], rep.worktrees_scanned, rep.files_scanned, rep.candidate_files,
            rep.deduped_files, rep.skipped_already_shared, rep.skipped_dirty, rep.skipped_other,
            rep.reclaimable_bytes, rep.reclaimed_bytes
        );
        source_json_append_kv(&j, ",\"filesystem\":", rep.filesystem);
        (void)source_buf_appendf(&j, ",\"cow_supported\":%s,\"elapsed_ms\":%.2f}\n", k_tf[rep.cow_supported], rep.elapsed_ms);
        source_flush_buf_stdout(&j);
    } else if (!opts->quiet) {
        bool ap = opts->apply;
        char sz_buf[32];
        format_bytes(ap ? rep.reclaimed_bytes : rep.reclaimable_bytes, sz_buf);
        printf(
            "Scanned %llu worktrees (%llu files): %llu %s files, %s %s\n",
            (unsigned long long)rep.worktrees_scanned,
            (unsigned long long)rep.files_scanned,
            (unsigned long long)(ap ? rep.deduped_files : rep.candidate_files),
            ap ? "deduped" : "candidate",
            sz_buf,
            ap ? "reclaimed" : "reclaimable"
        );
        if (!ap && rep.candidate_files > 0) {
            printf("re-run with --apply to reclaim %s\n", sz_buf);
        }
    }
    return 0;
}
