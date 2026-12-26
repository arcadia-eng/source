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

#define DEDUPE_NOINLINE SOURCE_COLD __attribute__((noinline))

#define DEDUPE_CMP_BUFSZ 65536u
#define EXT_FLAG_SHARED 1u
#define EXT_FLAG_ENCODED 2u
#define EXT_FLAG_PEER 4u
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
    bool index_dirty;
    source_index index;
    char segment[NAME_MAX + 1];
} dedupe_wt;

typedef struct {
    dev_t dev;
    ino_t ino;
    uint64_t size;
    uint64_t alloc_bytes;
    dedupe_wt *wt;
    const source_index_entry *entry;
    struct timespec mtime;
    struct timespec ctime;
#if defined(__linux__)
    bool read_only;
#endif
} dedupe_file;

typedef struct {
    const dedupe_file *file;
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
    union {
        struct {
            bool apply;
            bool saw_unsupported;
            bool large_odb_open;
            uint8_t *cmp_buf;
            span_vec spans;
            dedupe_wt *wts;
            size_t wt_count;
            size_t wt_cap;
            dedupe_file *files;
            size_t file_count;
            size_t file_cap;
            source_buf ob;
            const char *paths[3];
            const char *args[8];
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

static DEDUPE_NOINLINE void close_fd_pair(int fd, int dirfd, int root_fd) {
    if (fd >= 0) {
        close(fd);
    }
    if (dirfd >= 0 && dirfd != root_fd) {
        close(dirfd);
    }
}

static DEDUPE_NOINLINE void free_dedupe_wt(dedupe_wt *w) {
    source_index_free(&w->index);
    close(w->root_fd);
    free(w->root_dir);
    free(w->git_dir);
    free(w->index_path);
}

static SOURCE_COLD bool is_dirty_open_err(int err) {
    return err == ENOENT || err == ENOTDIR || err == ELOOP;
}

static DEDUPE_NOINLINE void record_skip(source_dedupe_report *rep, bool dirty) {
    if (dirty) {
        rep->skipped_dirty++;
    } else {
        rep->skipped_other++;
    }
}

static DEDUPE_NOINLINE bool resolve_path_from(const char *base_dir, const char *p, bool require_real, char out[SOURCE_PATH_MAX]) {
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

static DEDUPE_NOINLINE int git_lines(
    dedupe_run_state *rs, const char *cwd, const char *const *argv, const char **lines, size_t count
) {
    source_buf *buf = &rs->ob;
    source_buf_reset(buf);
    int rc = source_run_git_capture(cwd, argv, true, buf);
    if (rc) return rc;
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *line;
        size_t len;
        if (!source_next_line((const uint8_t *)buf->data, buf->len, &pos, &line, &len)) return 1;
        ((char *)line)[len] = 0;
        lines[i] = (const char *)line;
    }
    return 0;
}

static DEDUPE_NOINLINE bool run_git_resolve_one(
    dedupe_run_state *rs,
    const char *cwd,
    const char *const *argv,
    const char *fallback,
    bool require_real,
    char out[SOURCE_PATH_MAX]
) {
    const char *line = NULL;
    const char *val = !git_lines(rs, cwd, argv, &line, 1) && line[0] != '\0' ? line : fallback;
    return resolve_path_from(cwd, val, require_real, out);
}

static DEDUPE_NOINLINE int add_wt_unique(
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

static SOURCE_COLD int cmp_wt_root(const void *a, const void *b) {
    return strcmp(((const dedupe_wt *)a)->root_dir, ((const dedupe_wt *)b)->root_dir);
}

static DEDUPE_NOINLINE bool stat_matches_candidate(const struct stat *st, const dedupe_file *f) {
    const struct timespec *mt = &DEDUPE_STAT_MTIME(st);
    const struct timespec *ct = &DEDUPE_STAT_CTIME(st);
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_blocks != 0 &&
           st->st_dev == f->dev && st->st_ino == f->ino && (uint64_t)st->st_size == f->size &&
           mt->tv_sec == f->mtime.tv_sec && mt->tv_nsec == f->mtime.tv_nsec &&
           ct->tv_sec == f->ctime.tv_sec && ct->tv_nsec == f->ctime.tv_nsec;
}

typedef struct {
    int fd;
    const char *leaf;
} parent_dir;

static DEDUPE_NOINLINE int open_candidate(
    const dedupe_file *file, int flags, parent_dir *parent, struct stat *st, source_dedupe_report *rep
) {
    int root_fd = file->wt->root_fd;
    int dir_fd = root_fd;
    int fd = -1;
    const char *p = file->entry->path;
    const char *slash;
    bool dirty = false;
    while ((slash = strchr(p, '/')) != NULL) {
        size_t slen = (size_t)(slash - p);
        if (slen > NAME_MAX) goto skip;
        char *seg = file->wt->segment;
        memcpy(seg, p, slen);
        seg[slen] = '\0';
        int next_fd = openat(dir_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0) goto fail;
        if (dir_fd != root_fd) close(dir_fd);
        dir_fd = next_fd;
        p = slash + 1;
    }
    if (flags < 0) {
        if (fstatat(dir_fd, p, st, AT_SYMLINK_NOFOLLOW)) goto fail;
        fd = 0;
    } else {
        fd = openat(dir_fd, p, flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) goto fail;
        if (fstat(fd, st) || !stat_matches_candidate(st, file)) {
            dirty = true;
            goto skip;
        }
    }
    if (parent) *parent = (parent_dir){dir_fd, p};
    else if (dir_fd != root_fd) close(dir_fd);
    return fd;
fail:
    dirty = is_dirty_open_err(errno);
skip:
    close_fd_pair(fd, dir_fd, root_fd);
    record_skip(rep, dirty);
    return -1;
}

static SOURCE_COLD int cmp_u64(uint64_t a, uint64_t b) {
    return (a > b) - (a < b);
}

static DEDUPE_NOINLINE int cmp_group(const dedupe_file *a, const dedupe_file *b) {
    int c = cmp_u64((uint64_t)a->dev, (uint64_t)b->dev);
    if (!c) c = cmp_u64(a->size, b->size);
    return c ? c : source_oid_cmp(&a->entry->oid, &b->entry->oid);
}

static SOURCE_COLD int cmp_dedupe_file(const void *a, const void *b) {
    const dedupe_file *fa = a, *fb = b;
    int c = cmp_group(fa, fb);
    if (c ||
#if defined(__linux__)
        (c = (int)fb->read_only - (int)fa->read_only) != 0 ||
#endif
        (c = (fa->wt > fb->wt) - (fa->wt < fb->wt)) != 0) {
        return c;
    }
    return (fa->entry > fb->entry) - (fa->entry < fb->entry);
}

static SOURCE_COLD int cmp_span_phys(const void *a, const void *b) {
    return cmp_u64(((const extent_span *)a)->phys, ((const extent_span *)b)->phys);
}

static SOURCE_COLD int query_extent_range(int fd, uint64_t off, uint64_t rem, extent_info *out) {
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

static SOURCE_COLD bool push_span(span_vec *sv, extent_span span) {
    if (!source_vec_grow((void **)&sv->items, &sv->cap, sv->count + 1, sizeof(extent_span), 16)) {
        return false;
    }
    sv->items[sv->count++] = span;
    return true;
}

static DEDUPE_NOINLINE int inspect_extent_diff(
    int fd_a,
    int fd_b,
    const dedupe_file *file,
    uint32_t owner,
    span_vec *sv,
    cluster_member *member
) {
    uint64_t size = file->size;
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
        int rb = ra < 0 ? 0 : query_extent_range(fd_b, off, rem, &eb);
        if (fd_a < 0 && rb <= 0) {
            break;
        }
        if (ra < 0 || rb < 0) {
            if (sv != NULL) {
                sv->count = saved_count;
            }
            return ra < 0 ? -3 : -1;
        }
        if (!ra || !rb) {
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
    if (unshared > file->alloc_bytes) unshared = file->alloc_bytes;
    if (member) {
        member->file = file;
        member->mapped = all_mapped;
        member->unshared_bytes = unshared;
        member->ok = false;
    }
    return unshared == 0;
}

static bool span_held(const extent_span *s, const cluster_member *applied) {
    return s->owner == UINT32_MAX || (applied && !applied[s->owner].ok);
}

#if defined(__linux__)
static void mark_peer_spans(const span_vec *sv, const cluster_member *applied) {
    for (unsigned reverse = 0; reverse < 2; reverse++) {
        uint64_t first = 0, second = 0;
        uint32_t owner = UINT32_MAX;
        for (size_t i = 0; i < sv->count; i++) {
            extent_span *s = &sv->items[reverse ? sv->count - 1 - i : i];
            if (!reverse) s->flags &= (uint8_t)~EXT_FLAG_PEER;
            if ((s->flags & EXT_FLAG_ENCODED) || span_held(s, applied) || !s->len || s->phys > UINT64_MAX - s->len) continue;
            uint64_t start = reverse ? UINT64_MAX - (s->phys + s->len) : s->phys;
            uint64_t end = start + s->len;
            if ((s->owner == owner ? second : first) > start) s->flags |= EXT_FLAG_PEER;
            if (end > first) {
                if (owner != s->owner) second = first;
                first = end;
                owner = s->owner;
            } else if (s->owner != owner && end > second) {
                second = end;
            }
        }
    }
}
#endif

static DEDUPE_NOINLINE uint64_t cluster_bytes(
    const span_vec *sv,
    const cluster_member *members,
    size_t mcount,
    bool apply_mode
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
            mapped_alloc_cap += members[k].file->alloc_bytes;
        }
    }
    if (!sv->count) return unmapped_total;
    qsort(sv->items, sv->count, sizeof(*sv->items), cmp_span_phys);
    const cluster_member *applied = apply_mode ? members : NULL;
#if defined(__linux__)
    mark_peer_spans(sv, applied);
    uint64_t shared_end = 0;
#endif
    uint64_t mapped_total = 0, covered_end = 0, held_end = 0;
    for (size_t i = 0; i < sv->count;) {
        uint64_t pos = sv->items[i].phys;
#if defined(__linux__)
        size_t encoded = 0;
        bool held_encoded = false, private_encoded = false;
        uint64_t longest = 0;
#endif
        do {
            const extent_span *s = &sv->items[i++];
            bool held = span_held(s, applied);
#if defined(__linux__)
            if (s->flags & EXT_FLAG_ENCODED) {
                held_encoded |= held;
                private_encoded |= !(s->flags & EXT_FLAG_SHARED);
                encoded++;
                if (s->len > longest) longest = s->len;
                continue;
            }
#endif
            uint64_t end = pos + s->len;
            if (end <= pos) continue;
#if defined(__linux__)
            if (!held && (s->flags & (EXT_FLAG_SHARED | EXT_FLAG_PEER)) == EXT_FLAG_SHARED) {
                if (end > shared_end) {
                    uint64_t prev = shared_end;
                    shared_end = end;
                    end = prev;
                }
                if (end <= pos) continue;
            }
#endif
            if (end > covered_end) {
                mapped_total += end - (covered_end > pos ? covered_end : pos);
                covered_end = end;
            }
            if (held && end > held_end) {
                mapped_total -= end - (held_end > pos ? held_end : pos);
                held_end = end;
            }
        } while (i < sv->count && sv->items[i].phys == pos);
#if defined(__linux__)
        if (!held_encoded && (encoded >= 2 || private_encoded)) mapped_total += longest;
#endif
    }
    if (mapped_total > mapped_alloc_cap) {
        mapped_total = mapped_alloc_cap;
    }
    return unmapped_total + mapped_total;
}

static DEDUPE_NOINLINE bool pread_exact(int fd, uint8_t *buf, size_t want, uint64_t off) {
    while (want) {
        ssize_t n = pread(fd, buf, want, (off_t)off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        off += (size_t)n;
        buf += n;
        want -= (size_t)n;
    }
    return true;
}

static DEDUPE_NOINLINE int compare_fds_equal(int fd_a, int fd_b, uint64_t expected_size, uint8_t *cmp_buf) {
    uint8_t *other = cmp_buf + DEDUPE_CMP_BUFSZ;
    for (uint64_t off = 0; off < expected_size;) {
        uint64_t rem = expected_size - off;
        size_t want = rem > DEDUPE_CMP_BUFSZ ? DEDUPE_CMP_BUFSZ : (size_t)rem;
        if (!pread_exact(fd_a, cmp_buf, want, off) || !pread_exact(fd_b, other, want, off)) {
            return -1;
        }
        if (memcmp(cmp_buf, other, want) != 0) {
            return 0;
        }
        off += want;
    }
    struct stat st;
    if (fstat(fd_a, &st) || (uint64_t)st.st_size != expected_size) return -1;
    return !fstat(fd_b, &st) && (uint64_t)st.st_size == expected_size ? 1 : -1;
}

#if defined(__linux__)
static SOURCE_COLD bool fd_is_nocow(int fd) {
    int flags = 0;
    return ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0 && (flags & FS_NOCOW_FL) != 0;
}

static SOURCE_COLD int apply_dedupe_linux(
    int donor_fd,
    int target_fd,
    cluster_member *member,
    span_vec *sv
) {
    uint64_t size = member->file->size;
    uint64_t before_unshared = member->unshared_bytes;
    member->gained = 0;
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
        int32_t st;
        if (ioctl(donor_fd, FIDEDUPERANGE, &arg.range) < 0) {
            if (errno == EINTR) continue;
            st = -errno;
        } else {
            st = arg.range.info[0].status;
        }
        if (st != FILE_DEDUPE_RANGE_SAME) {
            if (st == FILE_DEDUPE_RANGE_DIFFERS) ret = 1;
            else if (!off && (st == -EOPNOTSUPP || st == -ENOSYS || st == -EXDEV || st == -EINVAL)) ret = -2;
            else ret = -1;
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
        cluster_member after;
        int irc = inspect_extent_diff(donor_fd, target_fd, member->file, UINT32_MAX, sv, &after);
        if (irc == -2) {
            return -3;
        }
        if (irc >= 0) {
            member->gained = before_unshared > after.unshared_bytes ? (before_unshared - after.unshared_bytes) : 0;
        } else {
            member->gained = off < before_unshared ? off : before_unshared;
        }
    }
    return ret;
}
#elif defined(__APPLE__)
static DEDUPE_NOINLINE bool acl_check_or_clear(int fd, bool clear) {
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

static DEDUPE_NOINLINE int apply_dedupe_darwin(
    const parent_dir *donor,
    const parent_dir *dst,
    int target_fd,
    const dedupe_file *target,
    const struct stat *target_st,
    uint8_t *cmp_buf,
    char *tmp_name
) {
    snprintf(tmp_name, 64, ".source-dedupe-%lx-%u", (unsigned long)getpid(), (unsigned int)arc4random());
    if (clonefileat(donor->fd, donor->leaf, dst->fd, tmp_name, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) != 0) {
        return -1;
    }
    int rc = -1;
    int tfd = openat(dst->fd, tmp_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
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
                    if (fstatat(dst->fd, dst->leaf, &tmp_st, AT_SYMLINK_NOFOLLOW) != 0 ||
                        !stat_matches_candidate(&tmp_st, target)) {
                        rc = 1;
                    } else if (renameat(dst->fd, tmp_name, dst->fd, dst->leaf) == 0) {
                        rc = 0;
                    }
                }
            }
        }
        close(tfd);
    }
    if (rc != 0) {
        (void)unlinkat(dst->fd, tmp_name, 0);
    }
    return rc;
}
#endif

static DEDUPE_NOINLINE int process_group(
    const dedupe_file *files,
    size_t n,
    dedupe_run_state *rs,
    source_dedupe_report *rep
) {
    uint8_t *cmp_buf = rs->cmp_buf;
    if (rep->cow_supported) {
        size_t i = 0;
        for (; i < n; i++) {
            const dedupe_wt *wt = files[i].wt;
            if (wt->cow_ok) break;
#if defined(__linux__)
            if (!wt->probe_reliable) break;
#endif
        }
        if (i == n) {
            rep->skipped_other += n - 1;
            return 0;
        }
    }
    cluster_member *members = calloc(n, sizeof(cluster_member) + 1u);
    if (members == NULL) {
        return -1;
    }
    uint8_t *state = (uint8_t *)(members + n);
    span_vec *sv = &rs->spans;
    int ret = 0;
#if defined(__APPLE__)
    uid_t my_uid = geteuid();
#endif
    for (size_t di = 0; di < n && ret == 0; di++) {
        if ((state[di] & 1u) != 0) {
            continue;
        }
        const dedupe_file *donor = &files[di];
        struct stat st;
#if defined(__APPLE__)
        parent_dir src;
        int donor_fd = open_candidate(donor, O_RDONLY, &src, &st, rep);
#else
        int donor_fd = open_candidate(donor, O_RDONLY, NULL, &st, rep);
#endif
        state[di] |= 1u;
        if (donor_fd < 0) continue;
#if defined(__linux__)
        bool donor_nocow = fd_is_nocow(donor_fd);
#endif
        size_t mcount = 0;
        sv->count = 0;
        for (size_t ti = di + 1; ti < n; ti++) {
            if ((state[ti] & 1u) != 0) {
                continue;
            }
            int tfd = -1;
            const dedupe_file *tf = &files[ti];
            if (tf->ino == donor->ino) {
                goto skip_other;
            }
            tfd = open_candidate(tf, O_RDONLY, NULL, &st, rep);
            if (tfd < 0) {
                state[ti] |= 1u;
                continue;
            }
#if defined(__linux__)
            if (fd_is_nocow(tfd) != donor_nocow) {
                close(tfd);
                continue;
            }
#elif defined(__APPLE__)
            if (st.st_flags != 0 || st.st_uid != my_uid ||
                acl_check_or_clear(tfd, false) || source_darwin_xattrs_op(tfd, NULL, -1, false, true)) {
                goto skip_other;
            }
#endif
            size_t sv_mark = sv->count;
            span_vec *spans = sv;
#if defined(__linux__)
            if (tf->read_only) spans = NULL;
#endif
            int sh = inspect_extent_diff(donor_fd, tfd, tf, (uint32_t)mcount, spans, &members[mcount]);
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
            if (eq <= 0) {
                sv->count = sv_mark;
                if (eq < 0) goto skip_other;
                state[ti] |= 2u;
                goto close_target;
            }
#if defined(__linux__)
            if (tf->read_only) {
                if (inspect_extent_diff(-1, tfd, tf, UINT32_MAX, sv, NULL) == -2) {
                    close(tfd);
                    ret = -1;
                    break;
                }
                goto skip_other;
            }
#endif
            mcount++;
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
        if (!ret && mcount) {
            if (inspect_extent_diff(-1, donor_fd, donor, UINT32_MAX, sv, NULL) == -2) {
                ret = -1;
            } else {
                rep->reclaimable_bytes += cluster_bytes(sv, members, mcount, false);
                rep->candidate_files += mcount;
            }
            if (ret == 0 && rs->apply) {
                bool any_applied = false;
                for (size_t k = 0; k < mcount; k++) {
                    cluster_member *cm = &members[k];
                    const dedupe_file *tf = cm->file;
#if defined(__linux__)
                    int tfd = open_candidate(tf, O_RDWR, NULL, &st, rep);
#else
                    parent_dir dst;
                    int tfd = open_candidate(tf, O_RDONLY, &dst, &st, rep);
#endif
                    if (tfd < 0) continue;
#if defined(__linux__)
                    int arc = apply_dedupe_linux(donor_fd, tfd, cm, sv);
                    close(tfd);
                    if (arc == -3) {
                        ret = -1;
                        break;
                    }
                    if (arc == -2) {
                        rs->saw_unsupported = true;
                    }
#else
                    int arc = apply_dedupe_darwin(&src, &dst, tfd, tf, &st, cmp_buf, rs->scratch[0]);
                    close_fd_pair(tfd, dst.fd, tf->wt->root_fd);
#endif
                    if (arc == 0) {
#if defined(__APPLE__)
                        tf->wt->index_dirty = true;
#endif
                        cm->ok = true;
                        any_applied = true;
                        rep->deduped_files++;
                    } else {
#if defined(__linux__)
                        if (cm->gained > 0) {
                            cm->ok = true;
                            any_applied = true;
                        }
#endif
                        record_skip(rep, arc > 0);
                    }
                }
                if (ret == 0 && any_applied) {
                    rep->reclaimed_bytes += cluster_bytes(sv, members, mcount, true);
                }
            }
        }
#if defined(__APPLE__)
        close_fd_pair(donor_fd, src.fd, donor->wt->root_fd);
#else
        close(donor_fd);
#endif
    }
    if (ret == 0) {
        for (size_t i = 0; i < n; i++) {
            if ((state[i] & 6u) == 2u && !files[i].wt->trust_ctime) {
                rep->skipped_dirty++;
            }
        }
    }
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

enum { FS_XFS, FS_BTRFS, FS_BCACHEFS, FS_OVERLAY, FS_EXT4, FS_TMPFS };

static SOURCE_COLD int dedupe_fs(const char *fs) {
    return source_word_index(fs, "xfs\0btrfs\0bcachefs\0overlayfs\0ext4\0tmpfs\0");
}

static SOURCE_COLD bool probe_linux_cow_noalloc(int dir_fd, const char *fs, bool *cow_out) {
    int type = dedupe_fs(fs);
    if (type == FS_XFS) {
        source_xfs_geom_v1 geom;
        memset(&geom, 0, sizeof(geom));
        if (dir_fd >= 0 && ioctl(dir_fd, _IOR('X', 100, source_xfs_geom_v1), &geom) == 0) {
            *cow_out = (geom.flags & (1u << 20)) != 0u;
            return true;
        }
        return false;
    }
    if (type < 0 || type == FS_OVERLAY) return false;
    *cow_out = type == FS_BTRFS || type == FS_BCACHEFS;
    return true;
}
#endif

DEDUPE_NOINLINE int source_dedupe_run(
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

    const char *env_idx = source_getenv_nonempty("GIT_INDEX_FILE");
    bool repo_ok = false;
    if (!env_idx && !source_repo_env()) {
        repo_ok = source_repo_discover(start_dir, repo) == SOURCE_OK;
    } else {
        static const char *const k_rev_argv[] = {"rev-parse", "--git-dir", "--git-common-dir", "--is-bare-repository", NULL};
        static const char *const k_top_argv[] = {"rev-parse", "--show-toplevel", NULL};
        const char **gl = rs->paths;
        if (!git_lines(rs, start_dir, k_rev_argv, gl, 3) &&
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
    }

    if (!repo_ok) {
        fatal_msg = "not a git repository";
        goto finish;
    }

    (void)source_config_load(repo->git_dir, repo->common_dir, repo->is_bare ? repo->git_dir : repo->top_level, NULL, &rs->base_cfg, NULL);

    size_t sort_start = 0;
    if (!env_idx && !rs->base_cfg.is_bare) {
        static const char *const query[] = {"--git-dir", NULL, "config", "--get", "core.worktree", NULL};
        memcpy(rs->args, query, sizeof(query));
        rs->args[1] = repo->common_dir;
        const char *cw_line = NULL;
        int cw_rc = git_lines(rs, repo->common_dir, rs->args, &cw_line, 1);
        if (cw_rc != 0 && cw_rc != 1) {
            fatal_msg = "failed to query git configuration";
            goto finish;
        }
        bool has_main = false;
        if (!cw_rc && cw_line[0] != '\0') {
            has_main = resolve_path_from(repo->common_dir, cw_line, true, scratch[0]);
        } else {
            const char *base = strrchr(repo->common_dir, '/');
            has_main = base != NULL && strcmp(base, "/.git") == 0 &&
                       lstat(repo->common_dir, &st) == 0 && S_ISDIR(st.st_mode) &&
                       source_path_dirname(repo->common_dir, scratch[0], SOURCE_PATH_MAX) == SOURCE_OK;
        }
        if (has_main && add_wt_unique(rs, scratch[0], repo->common_dir, NULL) < 0) goto fail_oom;
        sort_start = rs->wt_count;
    }
    if (!repo->is_bare && repo->top_level[0] != '\0' &&
        add_wt_unique(rs, repo->top_level, repo->git_dir, env_idx ? rs->index_override : NULL) < 0) {
        goto fail_oom;
    }
    if (!env_idx) {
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
    const dedupe_wt *sample = NULL;
    for (size_t i = 0; i < wt_count; i++) {
        dedupe_wt *wt = &wts[i];
        if (!wt->probe_reliable) {
            const char *probe_dir = wt->root_dir;
            bool probe_writable = false;
            for (int ai = 0; ai < 3; ai++) {
                const char *dir = ai == 0 ? wt->root_dir : ai == 1 ? wt->git_dir : repo->common_dir;
                if (access(dir, W_OK) == 0 &&
                    (ai == 0 || (stat(dir, &st) == 0 && st.st_dev == wt->root_dev))) {
                    probe_dir = dir;
                    probe_writable = true;
                    break;
                }
            }
            (void)source_cow_probe(probe_dir, probe_dir, &rs->probe);
#if defined(__linux__)
            bool cow_ok = rs->probe.supported;
            bool reliable = cow_ok || strncmp(rs->probe.detail, "FICLONE unsupported", 19) == 0;
            if (!reliable && probe_linux_cow_noalloc(wt->root_fd, rs->probe.fs_type, &cow_ok)) {
                reliable = true;
            }
            (void)probe_writable;
#else
            bool cow_ok = rs->probe.supported;
            bool reliable = cow_ok || probe_writable;
#endif
            for (size_t k = 0; k < wt_count; k++) {
                dedupe_wt *peer = &wts[k];
                if (reliable ? peer->root_dev == wt->root_dev : peer == wt) {
                    peer->cow_ok = cow_ok;
                    peer->probe_reliable = reliable;
                    source_copy_cstr(peer->fs_type, sizeof(peer->fs_type), rs->probe.fs_type);
                }
            }
        }
        if (wt->cow_ok && (!sample || strcmp(wt->root_dir, repo->top_level) == 0)) {
            sample = wt;
        }
    }
#if defined(__linux__)
    for (size_t i = 0; i < wt_count; i++) {
        if (!wts[i].cow_ok && !wts[i].probe_reliable && (unsigned)dedupe_fs(wts[i].fs_type) <= FS_OVERLAY) {
            any_linux_probe_pending = true;
        }
    }
#endif
    const char *fs_name;
    if (wt_count > 0) {
        fs_name = (sample ? sample : wts)->fs_type;
        report_out->cow_supported = sample != NULL;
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
            dedupe_file candidate;
            candidate.wt = wt;
            candidate.entry = e;
#if defined(__linux__)
            parent_dir dir;
            if (open_candidate(&candidate, -1, &dir, &st, report_out)) continue;
            candidate.read_only = S_ISREG(st.st_mode) && faccessat(dir.fd, dir.leaf, W_OK, scan_fflags) != 0;
            close_fd_pair(-1, dir.fd, wt->root_fd);
#else
            if (open_candidate(&candidate, -1, NULL, &st, report_out)) continue;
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
            candidate.dev = st.st_dev;
            candidate.ino = st.st_ino;
            candidate.size = fsz;
            candidate.alloc_bytes = blk_bytes < fsz ? blk_bytes : fsz;
            candidate.mtime = DEDUPE_STAT_MTIME(&st);
            candidate.ctime = DEDUPE_STAT_CTIME(&st);
            rs->files[rs->file_count++] = candidate;
            continue;
        scan_dirty:
            report_out->skipped_dirty++;
            continue;
        scan_other:
            report_out->skipped_other++;
        }
    }
    rs->apply = opts->apply;
    if (fatal_msg == NULL && rs->file_count > 1) {
        dedupe_file *files = rs->files;
        size_t file_count = rs->file_count;
        qsort(files, file_count, sizeof(dedupe_file), cmp_dedupe_file);
        rs->cmp_buf = malloc(DEDUPE_CMP_BUFSZ * 2u);
        if (rs->cmp_buf == NULL) {
            goto fail_oom;
        }
        for (size_t i = 0; i < file_count;) {
            size_t j = i + 1;
            while (j < file_count && !cmp_group(files + i, files + j)) {
                j++;
            }
            if (j - i >= 2 &&
                process_group(files + i, j - i, rs, report_out) != 0) {
                goto fail_oom;
            }
            i = j;
        }
    }
#if defined(__linux__)
    if (fatal_msg == NULL && opts->apply && !report_out->cow_supported) {
        if (report_out->deduped_files > 0) {
            report_out->cow_supported = true;
        } else if (rs->saw_unsupported) {
            fatal_msg = "copy-on-write deduplication is not supported on this filesystem";
        }
    }
#endif

#if defined(__APPLE__)
    for (size_t i = 0; fatal_msg == NULL && opts->apply && i < wt_count; i++) {
        if (!wts[i].index_dirty) {
            continue;
        }
        static const char *const refresh[] = {"--git-dir", NULL, "--work-tree", NULL, "update-index", "-q", "--refresh", NULL};
        memcpy(rs->args, refresh, sizeof(refresh));
        rs->args[1] = wts[i].git_dir;
        rs->args[3] = wts[i].root_dir;
        int urc = git_lines(rs, wts[i].root_dir, rs->args, NULL, 0);
        if (urc != 0 && urc != 1) {
            fatal_msg = "failed to refresh git index after dedupe";
            break;
        }
    }
#endif

    goto finish;
fail_oom:
    fatal_msg = "out of memory";
finish:
    if (rs != NULL) {
        if (rs->large_odb_open) {
            source_odb_close(&rs->large_odb);
        }
        free(rs->spans.items);
        free(rs->cmp_buf);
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

static SOURCE_COLD void format_bytes(uint64_t bytes, char *out) {
    static const char units[] = "KMG";
    if (bytes < 1024) {
        snprintf(out, 32, "%llu B", (unsigned long long)bytes);
        return;
    }
    unsigned u = (unsigned)(bytes >= (1u << 20)) + (unsigned)(bytes >= (1u << 30));
    unsigned shift = 10 * (u + 1);
    uint64_t tenths = (bytes * 10ULL + (1ULL << (shift - 1))) >> shift;
    snprintf(out, 32, "%llu.%llu %ciB", (unsigned long long)(tenths / 10), (unsigned long long)(tenths % 10), units[u]);
}

SOURCE_COLD int source_cmd_dedupe(const source_dedupe_opts *opts) {
    source_dedupe_report rep;
    char err_msg[256];
    int rc = source_dedupe_run(NULL, opts, &rep, err_msg, sizeof(err_msg));
    if (rc != 0) {
        return source_error(opts->json_output, err_msg, rc);
    }
    if (opts->json_output) {
#if defined(__APPLE__) && defined(__x86_64__)
        __attribute__((section("__DATA,__const")))
#endif
        static const char keys[] =
            "worktrees_scanned\0files_scanned\0candidate_files\0deduped_files\0"
            "skipped_already_shared\0skipped_dirty\0skipped_other\0reclaimable_bytes\0reclaimed_bytes\0";
        _Static_assert(offsetof(source_dedupe_report, filesystem) == 9 * sizeof(uint64_t), "dedupe counters");
        source_buf j = {0};
        (void)source_buf_appendf(&j, "{\"ok\":true,\"dry_run\":%s", opts->apply ? "false" : "true");
        const char *key = keys;
        for (size_t i = 0; i < offsetof(source_dedupe_report, filesystem); i += sizeof(uint64_t)) {
            uint64_t count;
            memcpy(&count, (const char *)&rep + i, sizeof(count));
            (void)source_buf_appendf(&j, ",\"%s\":%" PRIu64, key, count);
            key += strlen(key) + 1;
        }
        source_json_append_kv(&j, ",\"filesystem\":", rep.filesystem);
        (void)source_buf_appendf(&j, ",\"cow_supported\":%s,\"elapsed_ms\":%.2f}\n", rep.cow_supported ? "true" : "false", rep.elapsed_ms);
        source_flush_buf_stdout(&j);
    } else if (!opts->quiet) {
        bool ap = opts->apply;
        char *sz_buf = err_msg;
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
